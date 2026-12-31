#include "InfiCam.h"
#include "CameraSettings.h"
#include "InfiFrame.h"
#include "Tiny1C.h"
#include "Tiny2C.h"
#include "Utils.h"

#include <cstdint>
#include <pthread.h>
#include <cstring> /* memcpy() */
#include <android/log.h>
#include <sys/types.h>
#include <algorithm>

static constexpr int RAW_RANGE_AUTO_SHUTTER_SETTLE_MS = 20000;
static constexpr int RAW_RANGE_VALIDATION_SHUTTER_SETTLE_MS = 300;
static constexpr int RAW_RANGE_VALIDATION_OBSERVE_MS = 1000;
static constexpr int RAW_RANGE_VALIDATION_RETRY_SPACING_MS = 1000;
static constexpr int RAW_RANGE_VALIDATION_MAX_RETRIES = 3;
static constexpr float RAW_RANGE_MIN_VALID_VARIANCE = 0.001f;
static constexpr float RAW_RANGE_VARIANCE_DELTA_ABS = 0.025f; // 0.05C stddev squared delta
static constexpr float RAW_RANGE_VARIANCE_DELTA_REL = 0.025f;

static float temperature_variance(const float *temp, const int count, int &valid_count){
	double mean = 0.0;
	double m2 = 0.0;
	valid_count = 0;
	for(int i = 0 ; i < count ; i++){
		if(!std::isfinite(temp[i])){
			continue;
		}
		valid_count++;
		double delta = (double)temp[i] - mean;
		mean += delta / (double)valid_count;
		double delta2 = (double)temp[i] - mean;
		m2 += delta * delta2;
	}
	if(valid_count <= 1){
		return 0.0f;
	}
	return (float)(m2 / (double)valid_count);
}


/*
 * DATA OWNERSHIP:
 *
 * Raw sensors:
 *	InfiCam owns the data. Commands to change data trigger the "settings_callback" immediately.
 *
 * Split frame sensors (Tiny1-C, Tiny2C):
 *	Same as raw sensors.
 *
 * Non-raw sensors:
 *	Camera owns the data. InfiCam has a snapshot of the data updated when a new frame comes.
 *	If the new frame shows the settings have changed, we trigger the "settings_callback".
 *
 */


InfiCam::InfiCam(const void * p_inficam_jni): inficam_jni(p_inficam_jni){
	if(pthread_mutex_init(&shutter_mutex, nullptr) ||
	   pthread_cond_init(&shutter_request, nullptr) ||
	   pthread_mutex_init(&command_mutex, nullptr) ||
	   pthread_mutex_init(&cal_mutex, nullptr) ||
	   pthread_cond_init(&cal_request, nullptr) ||
	   pthread_create(&shutter_thread, nullptr, shutter_thread_func, (void *) this))
	{
		__android_log_assert(nullptr, LOG_TAG,"pthread initialization failed");
	}
}

InfiCam::~InfiCam(){
	disconnect();
	exit_all_theads = true;
	pthread_mutex_lock(&shutter_mutex);
	pthread_cond_signal(&shutter_request);
	pthread_mutex_unlock(&shutter_mutex);
	pthread_join(shutter_thread, nullptr);
	pthread_cond_destroy(&shutter_request);
	pthread_mutex_destroy(&shutter_mutex);
	pthread_mutex_destroy(&command_mutex);
	pthread_cond_destroy(&cal_request);
	pthread_mutex_destroy(&cal_mutex);
}





int InfiCam::connect(const int uvc_fd, int & output_width, int & output_height, settings_callback_t * p_settings_callback) {
	int width, height;
	bool use_raw_logic = false;
	bool use_split_frame = false;
	if (dev.connect(uvc_fd, width, height, use_raw_logic, use_split_frame)) {
		return 2;
	}
	cam_settings.use_raw_logic = use_raw_logic; //atomics, so we have to do it here
	cam_settings.use_split_frame = use_split_frame;
	const bool supported_width = width == 240 || width == 256 || width == 384 || width == 640;
	if(height <= 4 || !supported_width || (use_raw_logic && (width != 256 || height != 196))){
		LOGE("Unsupported camera stream layout: %dx%d raw=%d\n", width, height, use_raw_logic);
		dev.disconnect();
		return 3;
	}

	infiframe = new InfiFrame(cam_settings, width, height);
	packet_reconstruction_buffer = new uint16_t[infiframe->width*infiframe->stream_height];
	nonraw_frames_ready = false;
	nonraw_table_ready = false;
	raw_range_confirmed = false;
	raw_range_requested = false;

	output_width = infiframe->width;
	output_height = infiframe->vision_height;
	this->settings_callback = p_settings_callback;

	/*
	 * V1 cameras can select temperature mode before streaming. Keep this before
	 * dev.stream_start(): otherwise their first callbacks still contain the previous
	 * UVC mode and are neither valid 14-bit pixels nor valid settings metadata.
	 *
	 * V2/raw cameras intentionally select the mode after streaming because their
	 * calibration data is delivered through the stream.
	 */
	if(!cam_settings.use_raw_logic && !cam_settings.use_split_frame){
		pthread_mutex_lock(&command_mutex);
		dev.set_zoom_abs(CMD_MODE_TEMP);
		pthread_mutex_unlock(&command_mutex);
	}

	LOGD("Connected\n");
	return 0;
}

void InfiCam::disconnect(){
	if(infiframe == nullptr) return; //already disconnected
	stream_stop();
	dev.disconnect();

	delete infiframe;
	infiframe = nullptr;
	delete[] packet_reconstruction_buffer;
	packet_reconstruction_buffer = nullptr;
}

void InfiCam::start_raw_frame_validation(){
	if(!cam_settings.use_raw_logic || !smart_calibration_enabled.load()){
		is_calibrating = false;
		return;
	}
	range_validation_active = true;
	range_validation_started = false;
	range_validation_retry_count = 0;
	range_validation_retry_not_before = steady_clock::now();
	range_validation_start_variance = NAN;
	range_validation_start_valid_count = 0;
	is_calibrating = true;
}

void InfiCam::set_raw_validation_shutter(bool closed){
	pthread_mutex_lock(&shutter_mutex);
	if(closed){
		range_validation_holds_shutter = true;
		keep_shutter_closed = true;
		pthread_cond_signal(&shutter_request);
	} else if(range_validation_holds_shutter){
		range_validation_holds_shutter = false;
		keep_shutter_closed = false;
	}
	pthread_mutex_unlock(&shutter_mutex);
}


int InfiCam::stream_start(frame_callback_t *cb) {
	LOGD("Attempting to start stream\n");
	frame_callback = cb;
	frame_stats_start = steady_clock::now();
	received_frame_count = 0;
	delivered_frame_count = 0;
	nonraw_frames_ready = false;
	nonraw_table_ready = false;
	raw_range_confirmed = false;
	raw_range_requested = false;
	split_stream_start = steady_clock::now();
	split_table_ready = false;
	if (dev.stream_start(uvc_frame_callback, this,
						 infiframe->width, infiframe->stream_height,
						 cam_settings.use_raw_logic)) {
		dev.stream_stop();
		return 1;
	}
	is_ready = true;

	if(cam_settings.use_split_frame){
		pthread_mutex_lock(&shutter_mutex);
		split_busy = true;
		split_init_request = true;
		pthread_cond_signal(&shutter_request);
		pthread_mutex_unlock(&shutter_mutex);
		settle_start_time = steady_clock::now();
		LOGD("Split frame stream started.\n");
		return 0;
	}

	Utils::sleep(300); //from official implementation

	if(cam_settings.use_raw_logic){
		is_calibrating = true;
		LOGD("Sending sensor calibration download request.\n");
		pthread_mutex_lock(&command_mutex);
		dev.set_zoom_abs(CMD_DOWNLOAD_CAL);
		pthread_mutex_unlock(&command_mutex);
	}

	if(cam_settings.use_raw_logic){
		LOGD("Sending temp mode command\n");
		pthread_mutex_lock(&command_mutex);
		dev.set_zoom_abs(CMD_MODE_TEMP);
		pthread_mutex_unlock(&command_mutex);
	} else {
		/*
		 * CMD_MODE_TEMP was already sent before starting the stream. Frames
		 * received during the settling delay were deliberately ignored; frames
		 * after this point may initialize the V1 temperature table.
		 */
		nonraw_frames_ready = true;
	}

	//If the calibration isn't fully loaded after a while, try again from zero. Modified from the official implementation.
	if(cam_settings.use_raw_logic){
		steady_clock::time_point download_start = steady_clock::now();
		int attempts = 1; //we already sent one request
		while(infiframe->gain_k_line_counter != infiframe->vision_height){
			if(attempts > 3){
				dev.stream_stop();
				is_ready = false;
				is_calibrating = false;
				return 2;
			}
			Utils::sleep(100);
			int elapsed = Utils::ms_since(download_start);
			if(elapsed > 5000){//5000ms (7*25 lines per sec, should be plenty of times)
				LOGW("Timeout. Sending sensor calibration download request again.\n");
				infiframe->gain_k_line_counter = 0;
				pthread_mutex_lock(&command_mutex);
				dev.set_zoom_abs(CMD_DOWNLOAD_CAL);
				pthread_mutex_unlock(&command_mutex);
				download_start = steady_clock::now();
				attempts += 1;
			}
		}
		start_raw_frame_validation();
	}

	settle_start_time = steady_clock::now();
	refresh_auto_shut_interval();

	LOGD("Stream started successfully.\n");
	return 0;
}

void InfiCam::stream_stop() {
	if(!is_ready) { return; } //not running
	is_ready = false;
	nonraw_frames_ready = false;
	nonraw_table_ready = false;
	raw_range_confirmed = false;
	raw_range_requested = false;
	is_calibrating = false;
	is_shutter_calibrating = false;
	suppress_calibration = false;
	suppressed_calibration_pending = false;
	range_validation_active = false;
	range_validation_started = false;
	range_validation_retry_count = 0;
	pthread_mutex_lock(&shutter_mutex);
	range_validation_holds_shutter = false;
	keep_shutter_closed = false;
	pthread_mutex_unlock(&shutter_mutex);
	while(split_worker_active){ Utils::sleep(5); } //is_ready is false, so it gives up quickly
	pthread_mutex_lock(&cal_mutex);
	pthread_cond_broadcast(&cal_request);
	pthread_mutex_unlock(&cal_mutex);
	dev.stream_stop();
}



/*
 * "shutter_request" activates shutter immediately.
 * "shutter_request" is guaranteed to close the shutter, at worst we keep it closed longer than expected.
 */
void * InfiCam::shutter_thread_func(void * arg){
	auto * t = (InfiCam*) arg; //t -> this
	while(!t->exit_all_theads){
		pthread_mutex_lock(&t->shutter_mutex);
		if(!t->exit_all_theads && !t->split_pending()){ //requests may have come in while we were busy
			pthread_cond_wait(&t->shutter_request, &t->shutter_mutex);
		}
		if(t->exit_all_theads){
			pthread_mutex_unlock(&t->shutter_mutex);
			break;
		}
		if(!t->is_ready){
			t->split_init_request = t->split_shutter_request = false;
			t->split_gain_request = -1;
			t->split_busy = false;
			pthread_mutex_unlock(&t->shutter_mutex);
			continue;
		}
		if(t->cam_settings.use_split_frame){
			t->run_split_commands();
			pthread_mutex_unlock(&t->shutter_mutex);
			continue;
		}
		pthread_mutex_lock(&t->command_mutex);
		t->dev.set_zoom_abs(CMD_SHUTTER);
		pthread_mutex_unlock(&t->command_mutex);

		while(t->keep_shutter_closed){
			pthread_mutex_unlock(&t->shutter_mutex);
			Utils::sleep(100);
			pthread_mutex_lock(&t->command_mutex);
		t->dev.set_zoom_abs(CMD_SHUTTER);
		pthread_mutex_unlock(&t->command_mutex);
			pthread_mutex_lock(&t->shutter_mutex);
		}

		pthread_mutex_unlock(&t->shutter_mutex);
	}
	return nullptr;
}


void InfiCam::run_split_commands(){
	Tiny1C tiny1(dev, is_ready);
	Tiny2C tiny2(dev, is_ready);
	SplitCommands & commands = infiframe->stream_height == 386 ? (SplitCommands &)tiny2 : tiny1;
	split_worker_active = true;
	while(is_ready && split_pending()){
		const bool init = split_init_request;
		const bool shutter = split_shutter_request;
		const int gain = split_gain_request;
		split_init_request = split_shutter_request = false;
		split_gain_request = -1;
		pthread_mutex_unlock(&shutter_mutex);

		if(init){
			commands.init(); //We do the corrections ourselves, see InfiFrame::updateSplitTable()
		}
		if(gain >= 0){
			set_split_gain(commands, (SplitCommands::Gain)gain);
		}
		if(shutter && !commands.shutter_calibration()){
			LOGW("Shutter calibration failed.\n");
		}

		pthread_mutex_lock(&shutter_mutex);
	}
	split_busy = split_pending();
	split_worker_active = false;
}

void InfiCam::set_split_gain(SplitCommands & commands, const SplitCommands::Gain gain){
	SplitCommands::Gain current;
	if(commands.get_gain(current) && current == gain){
		return;
	}
	if(commands.set_gain(gain) || !is_ready){
		return;
	}
	LOGE("Range change failed.\n");
	if(commands.get_gain(current)){ //show the range that is really in use
		cam_settings.temperature_range = current == SplitCommands::GAIN_LOW ?
				CameraTemperatureRange::RANGE_120_400 : CameraTemperatureRange::RANGE_N20_120;
		settings_callback(inficam_jni, cam_settings);
	}
}


void InfiCam::calibrate(){
	if(!is_ready) { return; }
	if(suppress_calibration.load()){
		suppressed_calibration_pending = true;
		return;
	}
	suppressed_calibration_pending = false;
	if(cam_settings.use_split_frame){
		pthread_mutex_lock(&shutter_mutex);
		split_busy = true; //before is_shutter_calibrating, or the frame callback might think we're done
		split_shutter_request = true;
		calibration_shutter_time = steady_clock::now();
		is_calibrating = true;
		is_shutter_calibrating = true;
		pthread_cond_signal(&shutter_request);
		pthread_mutex_unlock(&shutter_mutex);
		return;
	}
	is_calibrating = true;
	is_shutter_calibrating = true;
	pthread_mutex_lock(&shutter_mutex);
	pthread_cond_signal(&shutter_request);
	pthread_mutex_unlock(&shutter_mutex);
	calibration_shutter_time = steady_clock::now();
	infiframe->start_calibration();
	refresh_auto_shut_interval();
}

bool InfiCam::isCalibrating(){
	return is_calibrating.load();
}

bool InfiCam::setCalibrationSuppressed(bool suppress){
	bool was_suppressed = suppress_calibration.exchange(suppress);
	if(!suppress && was_suppressed && suppressed_calibration_pending.exchange(false)){
		return true;
	}
	return false;
}

void InfiCam::setSmartCalibrationEnabled(bool enabled){
	smart_calibration_enabled = enabled;
	if(!enabled){
		range_validation_active = false;
		range_validation_started = false;
		range_validation_retry_count = 0;
		set_raw_validation_shutter(false);
		if(!is_shutter_calibrating.load()){
			is_calibrating = false;
			pthread_mutex_lock(&cal_mutex);
			pthread_cond_signal(&cal_request);
			pthread_mutex_unlock(&cal_mutex);
		}
	}
}

void InfiCam::lock_shutter(){
	if(!is_ready) { return; }
	if(cam_settings.use_split_frame){ //no known safe command for this
		LOGW("This camera can't keep its shutter closed.\n");
		return;
	}
	pthread_mutex_lock(&shutter_mutex);
	keep_shutter_closed = true;
	pthread_cond_signal(&shutter_request);
	pthread_mutex_unlock(&shutter_mutex);
}

void InfiCam::unlock_shutter(){
	if(!is_ready) { return; }
	pthread_mutex_lock(&shutter_mutex);
	keep_shutter_closed = false;
	pthread_mutex_unlock(&shutter_mutex);
}


/*
 * Checks if the sensor output is outside of the normal range. Only use when shutter is closed.
 * On startup and range change, the sensor outputs garbage for a little while. Restart calibration from scratch if so.
 */
bool InfiCam::reset_cal_on_bad_data(InfiCam * t, const uint16_t * frame){
	double avg = 0;
	for(int i = 0 ; i < t->infiframe->width*t->infiframe->vision_height ; i++){
		avg += frame[i];
	}
	avg /= (t->infiframe->width*t->infiframe->vision_height);
	//Detection of the sensor not being ready and outputting bad data.
	if(avg>0x4000*0.75 || avg<0x4000*0.01){	 //We are looking at the shutter and know it's at ambient temperature. //TODO: clean up
		t->calibrate(); //reset calibration to the beginning
		return true;
	}
	return false;
}

/*
 * The top of the frame is an image for display, the last 192 rows are the temperatures (the Tiny2C
 * has 2 rows with other information in between). The camera
 * does all the processing, and also triggers its own shutter when it drifts.
 */
void InfiCam::handle_split_frame(const uvc_frame_t *frame){
	const size_t pixels = (size_t)infiframe->width * infiframe->vision_height;
	const size_t total = (size_t)infiframe->width * infiframe->stream_height;
	if(frame->data == nullptr || frame->data_bytes != total * sizeof(uint16_t)){ //too long happens too, around shutter events
		LOGW("Ignoring malformed split frame (%zu bytes)\n", (size_t)frame->data_bytes);
		return;
	}
	const uint16_t * raw = (const uint16_t *)frame->data + (total - pixels);

	/* A cold camera sends a constant value for the first seconds. */
	if(Utils::ms_since(split_stream_start) < 15000 && std::equal(raw + 1, raw + pixels, raw)){
		return;
	}

	if(is_shutter_calibrating){
		if(split_busy || Utils::ms_since(calibration_shutter_time) < 800){
			return;
		}
		LOGI("Calibration complete\n");
		pthread_mutex_lock(&cal_mutex);
		is_shutter_calibrating = false;
		is_calibrating = false;
		pthread_cond_broadcast(&cal_request); //tell anyone waiting that cal is done
		pthread_mutex_unlock(&cal_mutex);
	}

	const CameraSettings current = cam_settings;
	if(!split_table_ready || current != split_table_settings){
		infiframe->updateSplitTable();
		split_table_settings = current;
		split_table_ready = true;
	}
	split_temp.resize(pixels);
	const int extrapolated_pixels = infiframe->split_frame_to_temp(raw, split_temp.data());
	delivered_frame_count++;
	frame_callback(inficam_jni, split_temp.data(), cam_settings, extrapolated_pixels);
}

/*
 * Receives the raw UVC frames.
 * If non-raw sensor, simply passes it along.
 * If raw sensor, decodes the packets, then applies calibration and pre-processing.
 *
 * Note: Packet decoding is only used by a single sensor with a known resolution. It uses hardcoded values.
 */
void InfiCam::uvc_frame_callback(uvc_frame_t *frame, void *user_ptr){
	auto * t = (InfiCam*) user_ptr;
	uint16_t * final_frame;
	t->received_frame_count++;
	const int stats_elapsed_ms = Utils::ms_since(t->frame_stats_start);
	if(stats_elapsed_ms >= 1000){
		const double stats_seconds = (double)stats_elapsed_ms / 1000.0;
		LOGI("Native frame stats: received=%.1ffps delivered=%.1ffps raw=%d\n",
			 (double)t->received_frame_count / stats_seconds,
			 (double)t->delivered_frame_count / stats_seconds,
			 (int)t->cam_settings.use_raw_logic);
		t->frame_stats_start = steady_clock::now();
		t->received_frame_count = 0;
		t->delivered_frame_count = 0;
	}

	if(t->cam_settings.use_split_frame){
		t->handle_split_frame(frame);
		return;
	}

	if(!t->cam_settings.use_raw_logic){
		const size_t expected_bytes =
				(size_t)t->infiframe->width *
				(size_t)t->infiframe->stream_height *
				sizeof(uint16_t);
		if(!t->nonraw_frames_ready.load()){
			return;
		}
		if(frame->data == nullptr || frame->data_bytes < expected_bytes){
			LOGW("Ignoring partial V1 frame (%zu/%zu bytes)\n",
					(size_t)frame->data_bytes, expected_bytes);
			return;
		}
	}


	if(t->cam_settings.use_raw_logic){ //Only the T2x V2 generation has this. Decoding uses fixed sizes.
		const int PREAMBLE = 6; //starts at offset 6
		const int HEADER = 6; //offset from marker to data
		const int STRIDE =	0x380C; //marker to marker distance
		const int PAYLOAD = 0x3800; //normal data size

		if(frame->data == nullptr || frame->data_bytes < (size_t)(7*STRIDE)){ //We may have junk left-over on connect
			LOGW("Ignoring partial frame (%zu/%d)\n",(size_t)frame->data_bytes,STRIDE*7);
			return;
		}
		bool complete_image = true;
		for(int i = 0 ; i < 7 ; i++){
			int current_marker_offset = PREAMBLE+i*STRIDE;
			uint16_t val = ((uint8_t*)frame->data)[current_marker_offset];
			if(val == 1) { //normal image
				memcpy((uint8_t*)t->packet_reconstruction_buffer+i*PAYLOAD,
					   (uint8_t*)frame->data+current_marker_offset+HEADER,
					   PAYLOAD);
			} else if (val == 2) { //k calibration data packet
				complete_image = false;
				LOGD("Received calibration packet %d/%d\n",t->infiframe->gain_k_line_counter+1,t->infiframe->vision_height);
				if(t->infiframe->gain_k_line_counter < t->infiframe->vision_height){ //calibration data is not fully downloaded
					memcpy((uint8_t*)t->infiframe->gain_k_buffer+(t->infiframe->gain_k_line_counter * t->infiframe->width*sizeof(uint16_t)),
						   (uint8_t*)frame->data + current_marker_offset + HEADER,
						   t->infiframe->width * sizeof(uint16_t));
					t->infiframe->gain_k_line_counter++;
				} else {
					LOGE("Ignoring extra calibration data !\n");
				}
			} else {
				LOGW("Corrupted data packet ! marker %d at position %d\n",val,current_marker_offset);
				complete_image = false;
			}
		}
		if(!complete_image){
			return;
		}

		final_frame = t->packet_reconstruction_buffer;
	} else {
		final_frame = (uint16_t *)frame->data;

		/*
		 * V1 temperature pixels are 14-bit. Reject the entire frame before
		 * reading its metadata: a stale mode-transition frame would otherwise
		 * publish nonsensical camera settings and index outside the table.
		 */
		const int vision_pixels = t->infiframe->width*t->infiframe->vision_height;
		for(int i = 0 ; i < vision_pixels ; i++){
			if(final_frame[i] > 0x3FFF){
				LOGW("Ignoring invalid V1 frame: pixel %d is 0x%04x\n",
					 i, final_frame[i]);
				return;
			}
		}

		CameraSettings ref_cam_settings = t->cam_settings;
		const uint16_t *metadata = final_frame + vision_pixels;
		if(!t->infiframe->updateSettings(metadata)){
			LOGW("Ignoring V1 frame with invalid settings metadata.\n");
			return;
		}
		const bool settings_changed = ref_cam_settings != t->cam_settings;
		if(!t->nonraw_table_ready || settings_changed){
			if(!t->infiframe->updateTable(final_frame)){
				LOGW("Ignoring V1 frame with invalid thermometry metadata.\n");
				return;
			}
			t->nonraw_table_ready = true;
		}
		if(settings_changed){ //Signal the app that the camera has new settings.
			t->settings_callback(t->inficam_jni, t->cam_settings);
		}
	}

	if(t->cam_settings.use_raw_logic){
		// The supported V2 protocol uses 6000/2000 reference counts in its
		// low/high range metadata. Do not interpret a transition frame using
		// the requested range before the camera has actually switched.
		const uint16_t reference = final_frame[t->infiframe->width*t->infiframe->vision_height + 256];
		const uint16_t expected = t->cam_settings.temperature_range == CameraTemperatureRange::RANGE_120_400 ? 2000 : 6000;
		if(reference != expected){
			t->raw_range_confirmed = false;
			// Allow the app to load its saved mode after stream startup, and
			// allow the firmware's observed ~4 s transition to finish.
			if(t->raw_range_requested.load() && Utils::ms_since(t->settle_start_time) >= 5000 &&
			   Utils::ms_since(t->raw_range_retry_time) >= 5000){
				LOGW("Raw range mismatch: requested=%d metadata_reference=%u expected=%u; re-sending range command.\n",
					 (int)t->cam_settings.temperature_range, reference, expected);
				pthread_mutex_lock(&t->command_mutex);
				t->dev.set_zoom_abs(expected == 2000 ? CMD_RANGE_400 : CMD_RANGE_120);
				pthread_mutex_unlock(&t->command_mutex);
				t->raw_range_retry_time = steady_clock::now();
			}
			return;
		}
		if(!t->raw_range_confirmed.exchange(true)){
			LOGI("Raw range confirmed: range=%d metadata_reference=%u\n", (int)t->cam_settings.temperature_range, reference);
		}
	}

	if(t->is_shutter_calibrating.load()){ //calibration result is not used on non-raw sensors
		int ms_since_shutter = Utils::ms_since(t->calibration_shutter_time);
		if(ms_since_shutter >= 800){ //Shutter is reopening
			if(!t->infiframe->end_calibration()){
				LOGD("Calibration table was invalid. Restarting calibration.\n");
				t->calibrate();
				return;
			}
			LOGI("Calibration complete\n");
			t->is_shutter_calibrating = false;
			if(t->range_validation_active.load() && t->cam_settings.use_raw_logic){
				LOGI("Starting closed-shutter raw frame validation after calibration %d/%d.\n",
					 t->range_validation_retry_count.load(), RAW_RANGE_VALIDATION_MAX_RETRIES);
				t->set_raw_validation_shutter(true);
				t->range_validation_start_time = steady_clock::now();
				t->range_validation_started = true;
				t->range_validation_start_variance = NAN;
				t->range_validation_start_valid_count = 0;
				t->is_calibrating = true;
			} else {
				t->is_calibrating = false;
				//tell anyone waiting that cal is done
				pthread_mutex_lock(&t->cal_mutex);
				pthread_cond_signal(&t->cal_request);
				pthread_mutex_unlock(&t->cal_mutex);
			}
		}
		else if (ms_since_shutter >= 350) { //Shutter is closed
			if(reset_cal_on_bad_data(t, final_frame)){
				LOGD("Received improbable image. Restarting calibration as sensor has not yet stabilized.\n");
				return;
			}
			CameraSettings ref_cam_settings = t->cam_settings;

			//we update table on every frame during calibration. Simpler to keep code clean that way. Also handles frame drops better by not depending on end_calibration being on time.
			if(!t->infiframe->calibrate_on_frame(final_frame)){ //For non-raw, we receive the new settings from the camera during the table update.
				LOGD("Skipping invalid calibration frame.\n");
				return;
			}

			if(ref_cam_settings != t->cam_settings){ // Signal the app that the camera has new settings. (Only happens on non-raw)
				t->settings_callback(t->inficam_jni, t->cam_settings);
			}
		}
	} else {
		long range_settle_time = Utils::ms_since(t->settle_start_time);
		bool range_is_settling = t->cam_settings.use_raw_logic &&
				range_settle_time < RAW_RANGE_AUTO_SHUTTER_SETTLE_MS;
		if(!t->is_calibrating.load() &&
		   !range_is_settling &&
		   t->auto_shut_data.enable &&
		   Utils::ms_since(t->calibration_shutter_time) > t->auto_shut_data.next_interval){
			t->calibrate();
			t->refresh_auto_shut_interval();
		}

		float temp_array[t->infiframe->width*t->infiframe->vision_height];
		int extrapolated_pixels = 0;
		if(t->cam_settings.use_raw_logic){
			if(t->infiframe->gain_k_line_counter < t->infiframe->vision_height){ //calibration data is not fully downloaded
				LOGW("Skipping frame. We won't have the K calibration data.\n");
				return;
			}
			uint16_t calibrated_frame[t->infiframe->width*t->infiframe->vision_height];
			t->infiframe->apply_calibration(final_frame, calibrated_frame);
			t->infiframe->destripe(calibrated_frame);
			t->infiframe->fix_dead_pixels(calibrated_frame);
			extrapolated_pixels = t->infiframe->frame_to_temp(calibrated_frame,temp_array);
		} else { //no processing required
			extrapolated_pixels = t->infiframe->frame_to_temp(final_frame,temp_array);
		}

		if(t->range_validation_active.load() && t->cam_settings.use_raw_logic){
			if(!t->range_validation_started.load()){
				int wait_ms = Utils::ms_since(t->range_validation_retry_not_before);
				if(t->range_validation_retry_count.load() > 0 &&
				   wait_ms >= 0 &&
				   t->range_validation_retry_count.load() <= RAW_RANGE_VALIDATION_MAX_RETRIES){
					LOGW("Raw range validation retry %d/%d starting after spacing delay.\n",
						 t->range_validation_retry_count.load(), RAW_RANGE_VALIDATION_MAX_RETRIES);
					t->calibrate();
				}
				return;
			}
			int elapsed = Utils::ms_since(t->range_validation_start_time);
			int valid_count = 0;
			float variance = temperature_variance(temp_array,
												  t->infiframe->width*t->infiframe->vision_height,
												  valid_count);
			if(elapsed < RAW_RANGE_VALIDATION_SHUTTER_SETTLE_MS){
				return;
			}
			if(std::isnan(t->range_validation_start_variance)){
				t->range_validation_start_variance = variance;
				t->range_validation_start_valid_count = valid_count;
				LOGI("Raw frame validation start variance=%f valid=%d.\n",
					 variance, valid_count);
				return;
			}
			if(elapsed < RAW_RANGE_VALIDATION_SHUTTER_SETTLE_MS +
					   RAW_RANGE_VALIDATION_OBSERVE_MS){
				return;
			}
			bool too_few_pixels =
					valid_count < (t->infiframe->width*t->infiframe->vision_height) / 2 ||
					t->range_validation_start_valid_count <
					(t->infiframe->width*t->infiframe->vision_height) / 2;
			bool implausibly_uniform =
					variance < RAW_RANGE_MIN_VALID_VARIANCE ||
					t->range_validation_start_variance < RAW_RANGE_MIN_VALID_VARIANCE;
			float variance_delta = fabsf(variance - t->range_validation_start_variance);
			float variance_limit = std::max(RAW_RANGE_VARIANCE_DELTA_ABS,
											std::max(variance,
													 t->range_validation_start_variance) *
											RAW_RANGE_VARIANCE_DELTA_REL);
			bool unstable = too_few_pixels || implausibly_uniform ||
					variance_delta > variance_limit;
			if(unstable){
				int retry_count = t->range_validation_retry_count.load();
				if(retry_count < RAW_RANGE_VALIDATION_MAX_RETRIES){
					t->range_validation_retry_count = retry_count + 1;
					LOGW("Raw frame validation failed after %d ms: start_variance=%f end_variance=%f delta=%f limit=%f start_valid=%d end_valid=%d uniform=%d. Scheduling recalibration %d/%d.\n",
						 elapsed,
						 t->range_validation_start_variance,
						 variance,
						 variance_delta,
						 variance_limit,
						 t->range_validation_start_valid_count,
						 valid_count,
						 implausibly_uniform,
						 retry_count + 1, RAW_RANGE_VALIDATION_MAX_RETRIES);
					t->range_validation_started = false;
					t->set_raw_validation_shutter(false);
					t->range_validation_retry_not_before =
							steady_clock::now() +
							std::chrono::milliseconds(RAW_RANGE_VALIDATION_RETRY_SPACING_MS);
					return;
				}
				LOGW("Raw frame validation still failed after %d retries: start_variance=%f end_variance=%f delta=%f limit=%f start_valid=%d end_valid=%d uniform=%d. Releasing frame.\n",
					 retry_count,
					 t->range_validation_start_variance,
					 variance,
					 variance_delta,
					 variance_limit,
					 t->range_validation_start_valid_count,
					 valid_count,
					 implausibly_uniform);
				t->range_validation_active = false;
				t->range_validation_started = false;
				t->set_raw_validation_shutter(false);
				t->is_calibrating = false;
				pthread_mutex_lock(&t->cal_mutex);
				pthread_cond_signal(&t->cal_request);
				pthread_mutex_unlock(&t->cal_mutex);
				return;
			}
			LOGI("Raw frame validation accepted after %d ms: start_variance=%f end_variance=%f delta=%f limit=%f start_valid=%d end_valid=%d uniform=%d retries=%d.\n",
				 elapsed,
				 t->range_validation_start_variance,
				 variance,
				 variance_delta,
				 variance_limit,
				 t->range_validation_start_valid_count,
				 valid_count,
				 implausibly_uniform,
				 t->range_validation_retry_count.load());
			t->range_validation_active = false;
			t->range_validation_started = false;
			t->set_raw_validation_shutter(false);
			t->is_calibrating = false;
			pthread_mutex_lock(&t->cal_mutex);
			pthread_cond_signal(&t->cal_request);
			pthread_mutex_unlock(&t->cal_mutex);
			return;
		}

		t->delivered_frame_count++;
		t->frame_callback(t->inficam_jni, temp_array, t->cam_settings, extrapolated_pixels); //callback the app with the temperature frame
	}
}




void InfiCam::set_float(const int addr, const float val){
	LOGD("Sending float command addr=%d val=%f\n",addr,val);

	auto *p = (uint8_t *) &val;
	pthread_mutex_lock(&command_mutex);
	dev.set_zoom_abs((((addr + 0) & 0xFF) << 8) | p[0]);
	dev.set_zoom_abs((((addr + 1) & 0xFF) << 8) | p[1]);
	dev.set_zoom_abs((((addr + 2) & 0xFF) << 8) | p[2]);
	dev.set_zoom_abs((((addr + 3) & 0xFF) << 8) | p[3]);
	pthread_mutex_unlock(&command_mutex);
}

void InfiCam::set_ushort(const int addr, const uint16_t val) {
	LOGD("Sending ushort command addr=%d val=%d\n",addr,val);

	auto *p = (uint8_t *) &val;
	pthread_mutex_lock(&command_mutex);
	dev.set_zoom_abs((((addr + 0) & 0xFF) << 8) | p[0]);
	dev.set_zoom_abs((((addr + 1) & 0xFF) << 8) | p[1]);
	pthread_mutex_unlock(&command_mutex);
}


std::vector<std::array<float,2>> InfiCam::get_ranges(){
	return cam_settings.get_temperature_ranges();
}


void InfiCam::set_range(const int range) {
	if(!is_ready) { return; }
	if(range < 0 || range > 1){
		LOGE("Invalid temperature range id %d.\n", range);
		return;
	}

	const auto requested_range = (CameraTemperatureRange)range;
	if(cam_settings.use_split_frame){
		pthread_mutex_lock(&shutter_mutex);
		split_busy = true;
		split_gain_request = range == 0 ? SplitCommands::GAIN_HIGH : SplitCommands::GAIN_LOW;
		pthread_cond_signal(&shutter_request);
		pthread_mutex_unlock(&shutter_mutex);
		if(cam_settings.temperature_range != requested_range){
			cam_settings.temperature_range = requested_range;
			settings_callback(inficam_jni, cam_settings);
		}
		return;
	}
	raw_range_requested = true;
	LOGD("set_range %d (cur %d)\n", range, (int)cam_settings.temperature_range);
	if(cam_settings.use_raw_logic && raw_range_confirmed.load() && requested_range == cam_settings.temperature_range){
		LOGD("Ignoring.\n");
		return;
	}

	raw_range_confirmed = false;
	pthread_mutex_lock(&command_mutex);
	dev.set_zoom_abs((requested_range == CameraTemperatureRange::RANGE_120_400) ? CMD_RANGE_400 : CMD_RANGE_120);
	pthread_mutex_unlock(&command_mutex);

	settle_start_time = steady_clock::now();
	refresh_auto_shut_interval();

	if(cam_settings.temperature_range != requested_range){
		cam_settings.temperature_range = requested_range;
		if(cam_settings.use_raw_logic){
			start_raw_frame_validation();
		} else {
			nonraw_table_ready = false;
		}
		settings_callback(inficam_jni, cam_settings);
	}
}


void InfiCam::set_correction(const float corr) {
	if(!is_ready) { return; }
	if(!std::isfinite(corr)){ LOGE("Ignoring non-finite correction.\n"); return; }
	LOGD("set_correction %f (cur %f)\n",corr,(float)cam_settings.temperature_correction);
	if(settings_are_local()){
		if(cam_settings.temperature_correction != corr){
			cam_settings.temperature_correction = corr;
			settings_callback(inficam_jni, cam_settings);
		} else {LOGD("Ignoring\n");}
	} else {
		set_float(ADDR_CORRECTION, corr);
	}
}

void InfiCam::set_temp_reflected(const float t_ref) {
	if(!is_ready) { return; }
	if(!std::isfinite(t_ref) || t_ref <= -273.15f){ LOGE("Ignoring invalid reflected temperature.\n"); return; }
	LOGD("set_temp_reflected %f (cur %f)f\n",t_ref,(float)cam_settings.reflection_temperature);
	if(settings_are_local()){
		if(cam_settings.reflection_temperature != t_ref){
			cam_settings.reflection_temperature = t_ref;
			settings_callback(inficam_jni, cam_settings);
		} else {LOGD("Ignoring\n");}
	} else {
		set_float(ADDR_TEMP_REFLECTED, t_ref);
	}
}

void InfiCam::set_temp_air(const float t_air) {
	if(!is_ready) { return; }
	if(!std::isfinite(t_air) || t_air <= -273.15f){ LOGE("Ignoring invalid air temperature.\n"); return; }
	LOGD("set_temp_air %f (cur %f)\n",t_air,(float)cam_settings.air_temperature);
	if(settings_are_local()){
		if(cam_settings.air_temperature != t_air){
			cam_settings.air_temperature = t_air;
			settings_callback(inficam_jni, cam_settings);
		} else {LOGD("Ignoring\n");}
	} else {
		set_float(ADDR_TEMP_AIR, t_air);
	}
}

void InfiCam::set_humidity(const float humi) {
	if(!is_ready) { return; }
	if(!std::isfinite(humi)){ LOGE("Ignoring non-finite humidity.\n"); return; }
	const float safe_humi = std::clamp(humi, 0.0f, 1.0f);
	LOGD("set_humidity %f (normalized %f, cur %f)\n",humi,safe_humi,(float)cam_settings.humidity);
	if(settings_are_local()){
		if(cam_settings.humidity != safe_humi){
			cam_settings.humidity = safe_humi;
			settings_callback(inficam_jni, cam_settings);
		} else {LOGD("Ignoring\n");}
	} else {
		set_float(ADDR_HUMIDITY, safe_humi);
	}
}

void InfiCam::set_emissivity(const float emi) {
	if(!is_ready) { return; }
	const float safe_emi = std::isfinite(emi) ? std::clamp(emi, 0.01f, 1.0f) : 0.95f;
	LOGD("set_emissivity %f (normalized %f, cur %f)\n",
			emi, safe_emi, (float) cam_settings.emissivity);
	if(settings_are_local()){
		if(cam_settings.emissivity != safe_emi){
			cam_settings.emissivity = safe_emi;
			settings_callback(inficam_jni, cam_settings);
		} else {LOGD("Ignoring\n");}
	} else {
		set_float(ADDR_EMISSIVITY, safe_emi);
	}
}

void InfiCam::set_distance(const uint16_t dist) {
	if(!is_ready) { return; }
	LOGD("set_distance %d (cur %d)\n",dist,(int)cam_settings.distance);
	if(settings_are_local()){
		if(cam_settings.distance != dist){
			cam_settings.distance = dist;
			settings_callback(inficam_jni, cam_settings);
		} else {LOGD("Ignoring\n");}
	} else {
		set_ushort(ADDR_DISTANCE, dist);
	}
}

void InfiCam::store_params(){
	if(!is_ready) { return; }
	if(settings_are_local()){
		LOGE("Saving parameters to this camera is not possible.");
	} else {
		LOGD("Saving parameters to camera.");
		pthread_mutex_lock(&command_mutex);
		dev.set_zoom_abs(CMD_STORE);
		pthread_mutex_unlock(&command_mutex);
	}
}

void InfiCam::refresh_auto_shut_interval(){
	long settle_time = Utils::ms_since(settle_start_time);

	int interval = (int)((float)(auto_shut_data.interval_max-auto_shut_data.interval_min) *
						 pow(std::clamp((float)settle_time / (float)auto_shut_data.interval_max,0.0f,1.0f),1.3f) +
						 (float)auto_shut_data.interval_min);
	LOGD("Shutter interval will be %d ms. Sensor has been settling for %ld ms\n",interval,settle_time);
	auto_shut_data.next_interval = interval;
}

void InfiCam::set_auto_shutter_settings(bool enable, int interval_min, int interval_max){
	auto_shut_data.enable = enable;
	auto_shut_data.interval_min = interval_min;
	auto_shut_data.interval_max = interval_max;
	refresh_auto_shut_interval();
}
