#include "Tiny2C.h"

#include <chrono>
#include "Utils.h"

static const uint8_t REQ_COMMAND = 0x20;
static const uint8_t REQ_RESPONSE = 0x21;
static const uint8_t REQ_STATUS = 0x22;

static uint16_t crc16(const uint8_t *data, int len) { /* CCITT, starting at 0. */
	uint16_t crc = 0;
	for (int i = 0; i < len; ++i) {
		crc ^= data[i] << 8;
		for (int j = 0; j < 8; ++j)
			crc = (crc & 0x8000) ? (crc << 1) ^ 0x1021 : crc << 1;
	}
	return crc;
}

bool Tiny2C::wait_done(int timeout_ms) {
	const auto start = steady_clock::now();
	while (keep_going) {
		uint8_t status = 0xFF;
		if (!dev.vendor_read(REQ_STATUS, 0, 0, &status, 1))
			return false;
		if (status == 2 || status == 3)
			return true;
		if (status != 1) { /* 1 is busy. */
			LOGW("Tiny2C command error, status=0x%02x\n", status);
			return false;
		}
		if (Utils::ms_since(start) > timeout_ms) {
			LOGW("Tiny2C command timed out.\n");
			return false;
		}
		Utils::sleep(5);
	}
	return false;
}

/* If response is set, a single byte is read back. */
bool Tiny2C::command(uint8_t op0, uint8_t op1, uint8_t op2, uint8_t param, int timeout_ms, uint8_t *response) {
	uint8_t cmd[18] = { op0, op1, op2, 0, param };
	cmd[12] = response ? 1 : 0;
	const uint16_t crc = crc16(cmd, 16);
	cmd[16] = crc;
	cmd[17] = crc >> 8;
	if (!keep_going || !dev.vendor_write(REQ_COMMAND, 0, 0, cmd, sizeof(cmd)) || !wait_done(timeout_ms))
		return false;
	return !response || (dev.vendor_read(REQ_RESPONSE, 0, 0, response, 1) && wait_done(timeout_ms));
}

bool Tiny2C::init() {
	const auto start = steady_clock::now();
	Gain gain;
	while (!get_gain(gain)) {
		if (!keep_going || Utils::ms_since(start) > 10000) {
			LOGE("Tiny2C does not answer to commands.\n");
			return false;
		}
		Utils::sleep(100);
	}
	if (!command(0x10, 0x07, 0x46, 0, 3000)) /* Environment correction off. */
		LOGW("Could not disable the camera's own corrections, temperatures may be off.\n");
	return true;
}

bool Tiny2C::shutter_calibration() {
	return command(0x10, 0x02, 0x43, 0, 8000);
}

bool Tiny2C::set_gain(Gain gain) {
	return command(0x01, 0x2f, 0x41, gain, 22000);
}

bool Tiny2C::get_gain(Gain &gain) {
	uint8_t value;
	if (!command(0x01, 0x2f, 0x81, 0, 2000, &value))
		return false;
	gain = value == 0 ? GAIN_LOW : GAIN_HIGH;
	return true;
}
