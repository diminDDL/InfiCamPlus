#ifndef INFICAM_H_
#define INFICAM_H_

#include "CameraSettings.h"
#include "UVCDevice.h"
#include "InfiFrame.h"
#include "SplitCommands.h"
#include <cstdint>
#include <cmath> /* NAN */
#include <future>
#include <pthread.h>
#include <sys/types.h>
#include <chrono>
#include <atomic>

using steady_clock = std::chrono::steady_clock;

/* This one is for actually interacting with the thermal camera, wraps UVCDevice and InfiFrame.
 *
 * Note that because Android does not allow libusb to do device discovery related stuff, there is
 *   no way to detect when the device has disconnected here, this has to be implemented separately.
 *
 * The callback given to stream_start() can block as long as it wants since libuvc has a separate
 *   thread dedicated to calling the user callback, in the worst case a few frames are missed.
 */

typedef struct {
	bool enable;
	int interval_min;
	int interval_max;
	int next_interval;
} AutoShutterData;

class InfiCam {
	static const int CMD_SHUTTER = 0x8000;
	static const int CMD_DOWNLOAD_CAL = 0x8081; //Only for raw sensors. Asks the camera to send the per-pixel calibration data.
	static const int CMD_MODE_TEMP = 0x8004;

	static const int CMD_RANGE_120 = 0x8020;
	static const int CMD_RANGE_400 = 0x8021;

	static const int CMD_STORE = 0x80FF;
	static const int ADDR_CORRECTION = 0;
	static const int ADDR_TEMP_REFLECTED = 4;
	static const int ADDR_TEMP_AIR = 8;
	static const int ADDR_HUMIDITY = 12;
	static const int ADDR_EMISSIVITY = 16;
	static const int ADDR_DISTANCE = 20;


	typedef void (frame_callback_t)(const void *inficam_jni, const float *temp, const CameraSettings& p_cam_settings, int extrapolated_pixels);
	typedef void (settings_callback_t)(const void *inficam_jni, const CameraSettings& cam_settings);

private:
	std::atomic_bool exit_all_theads = false;

	//data
	const void * inficam_jni;
	UVCDevice dev;
	InfiFrame * infiframe{};
	AutoShutterData auto_shut_data{false, 0, 0, 0};
	steady_clock::time_point calibration_shutter_time; //time since start of last calibration
	steady_clock::time_point settle_start_time; //time since last upsetting event (startup, range change)
	uint16_t* packet_reconstruction_buffer = nullptr; //temporary, only used for raw sensor
	std::atomic_bool is_ready = false; //is camera streaming, initialized and ready to accept commands
	std::atomic_bool nonraw_frames_ready = false; //V1 frames are unsafe until temperature mode has settled
	std::atomic_bool raw_range_requested = false; // app has applied its saved range
	std::atomic_bool raw_range_confirmed = false; // confirmed against V2 frame metadata
	steady_clock::time_point raw_range_retry_time{};
	std::atomic_bool nonraw_table_ready = false; //V1 conversion table is initialized from the first valid frame
	std::atomic_bool is_calibrating = false; //is in the process of calibrating
	std::atomic_bool is_shutter_calibrating = false; //manual/auto shutter calibration is running
	std::atomic_bool suppress_calibration = false; //temporarily delay calibration requests
	std::atomic_bool suppressed_calibration_pending = false;
	std::atomic_bool smart_calibration_enabled = true;
	std::atomic_bool range_validation_active = false;
	std::atomic_bool range_validation_started = false;
	std::atomic_int range_validation_retry_count = 0;
	steady_clock::time_point range_validation_start_time;
	steady_clock::time_point range_validation_retry_not_before;
	float range_validation_start_variance = NAN;
	int range_validation_start_valid_count = 0;
	bool range_validation_holds_shutter = false;
	steady_clock::time_point frame_stats_start;
	uint64_t received_frame_count = 0;
	uint64_t delivered_frame_count = 0;

	//synchronisation
	pthread_mutex_t command_mutex{};

	//callbacks
	frame_callback_t *frame_callback{};
	settings_callback_t *settings_callback{};

	//shutter
	pthread_t shutter_thread{};
	pthread_mutex_t shutter_mutex{};
	pthread_cond_t shutter_request{};
	bool keep_shutter_closed = false;
	static void * shutter_thread_func(void *arg);


	static void uvc_frame_callback(uvc_frame_t *frame, void *user_ptr);

	static bool reset_cal_on_bad_data(InfiCam * t, const uint16_t * frame);

	void set_float(const int addr, const float val);
	void set_ushort(const int addr, const uint16_t val);

	/*
	 * Split frame (Tiny1-C, Tiny2C) cameras. Their commands take up to 30s, so the shutter thread runs them:
	 * set a request, split_busy, and signal shutter_request, all while holding shutter_mutex.
	 */
	bool split_init_request = false;
	bool split_shutter_request = false;
	int split_gain_request = -1; //SplitCommands::Gain, -1 for none
	std::atomic_bool split_busy = false; //requests are queued or running
	std::atomic_bool split_worker_active = false; //the shutter thread is using the USB connection
	steady_clock::time_point split_stream_start;
	std::vector<float> split_temp; //output frame
	CameraSettings split_table_settings; //settings that the conversion table was made with
	bool split_table_ready = false;

	bool split_pending() const { return split_init_request || split_shutter_request || split_gain_request >= 0; }
	void run_split_commands(); //shutter thread only, with shutter_mutex held
	void set_split_gain(SplitCommands & commands, SplitCommands::Gain gain);
	void handle_split_frame(const uvc_frame_t *frame);

	/* These don't store settings themselves, so we own the data (see DATA OWNERSHIP). */
	bool settings_are_local() const { return cam_settings.use_raw_logic || cam_settings.use_split_frame; }

	void refresh_auto_shut_interval();
	void start_raw_frame_validation();
	void set_raw_validation_shutter(bool closed);

public:
	InfiCam(const void * inficam_jni);
	~InfiCam();

	//data
	CameraSettings cam_settings; //to allow JNI to read current settings

	pthread_mutex_t cal_mutex{}; //to allow JNI to wait until calibration is complete
	pthread_cond_t cal_request{};

	int connect(int uvc_fd, int & output_width, int & output_height, settings_callback_t * settings_callback);
	void disconnect();

	int stream_start(frame_callback_t *cb);
	void stream_stop(); /* Attempting to stop stream is okay even when no stream. */


	void calibrate();
	bool isCalibrating();
	bool setCalibrationSuppressed(bool suppress);
	void setSmartCalibrationEnabled(bool enabled);
	void lock_shutter();
	void unlock_shutter();

	std::vector<std::array<float,2>> get_ranges();
	void set_range(const int range);
	void set_correction(const float corr);
	void set_temp_reflected(const float t_ref);
	void set_temp_air(const float t_air);
	void set_humidity(const float humi);
	void set_emissivity(const float emi);
	void set_distance(const uint16_t dist);
	void store_params(); /* Store user memory to camera so values remain when reconnecting. */

	void set_auto_shutter_settings(bool enable, int interval_min, int interval_max);

};

#endif /* INFICAM_H_ */
