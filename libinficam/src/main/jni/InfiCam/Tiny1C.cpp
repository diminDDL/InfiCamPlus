#include "Tiny1C.h"

#include <chrono>
#include "Utils.h"

static const uint16_t REG_STATUS = 0x0200;
static const uint16_t REG_CMD = 0x1d00; /* Writing here executes the command. */
static const uint16_t REG_CMD_DATA = 0x1d08;
static const uint16_t REG_CMD_LONG = 0x9d00; /* First half of a long command, second goes to REG_CMD_DATA. */
static const uint16_t REG_LONG_RESULT = 0x1d10;

static const uint16_t CMD_SHUTTER_CAL = 0xc10d;
static const uint16_t CMD_GET_PARAM = 0x8514;
static const uint16_t CMD_SET_PARAM = 0xc514;

static bool read_reg(UVCDevice &dev, uint16_t addr, uint8_t *data, uint16_t len) {
	return dev.vendor_read(0x44, 0x78, addr, data, len);
}

static bool write_reg(UVCDevice &dev, uint16_t addr, const uint8_t *data, uint16_t len) {
	return dev.vendor_write(0x45, 0x78, addr, data, len);
}

static void put_be32(uint8_t *p, uint32_t v) {
	p[0] = v >> 24;
	p[1] = v >> 16;
	p[2] = v >> 8;
	p[3] = v;
}

bool Tiny1C::wait_ready(int timeout_ms) {
	const auto start = steady_clock::now();
	while (keep_going) {
		uint8_t status = 0;
		if (!read_reg(dev, REG_STATUS, &status, 1))
			return false;
		if ((status & 0x03) == 0) { /* Not busy, the other bits are the error code. */
			if (status & 0xFC)
				LOGW("Tiny1-C command error, status=0x%02x\n", status);
			return (status & 0xFC) == 0;
		}
		if (Utils::ms_since(start) > timeout_ms) {
			LOGW("Tiny1-C command timed out.\n");
			return false;
		}
		Utils::sleep(5);
	}
	return false;
}

bool Tiny1C::wait_alive(int timeout_ms) {
	const auto start = steady_clock::now();
	while (keep_going && Utils::ms_since(start) <= timeout_ms) {
		if (wait_ready(500))
			return true;
		Utils::sleep(100);
	}
	return false;
}

bool Tiny1C::send_long(uint16_t cmd, uint16_t p1, uint32_t p2, uint32_t p4) {
	/* The opcode is little endian, parameters are big endian. */
	uint8_t a[8] = { (uint8_t)cmd, (uint8_t)(cmd >> 8), (uint8_t)(p1 >> 8), (uint8_t)p1 };
	uint8_t b[8] = {};
	put_be32(a + 4, p2);
	put_be32(b + 4, p4);
	return keep_going && write_reg(dev, REG_CMD_LONG, a, sizeof(a)) &&
		write_reg(dev, REG_CMD_DATA, b, sizeof(b));
}

bool Tiny1C::shutter_calibration() {
	uint8_t a[8] = { (uint8_t)CMD_SHUTTER_CAL, (uint8_t)(CMD_SHUTTER_CAL >> 8), 1 };
	return keep_going && write_reg(dev, REG_CMD, a, sizeof(a)) && wait_ready(8000);
}

bool Tiny1C::set_param(Param id, uint16_t value) {
	/* The camera recalibrates itself when the gain changes, that takes long. */
	return send_long(CMD_SET_PARAM, id, value, 0) && wait_ready(id == PARAM_GAIN ? 30000 : 3000);
}

bool Tiny1C::get_param(Param id, uint16_t &value) {
	uint8_t r[2];
	if (!send_long(CMD_GET_PARAM, id, 0, sizeof(r)) || !wait_ready(2000) ||
			!read_reg(dev, REG_LONG_RESULT, r, sizeof(r)))
		return false;
	value = (uint16_t)(r[0] << 8 | r[1]);
	return true;
}

bool Tiny1C::init() {
	if (!wait_alive(10000)) {
		LOGE("Tiny1-C does not answer to commands.\n");
		return false;
	}
	if (!set_param(PARAM_EMISSIVITY, UNITY) || !set_param(PARAM_TRANSMITTANCE, UNITY))
		LOGW("Could not neutralize the camera's own corrections, temperatures may be off.\n");
	return true;
}

bool Tiny1C::set_gain(Gain gain) {
	return set_param(PARAM_GAIN, gain);
}

bool Tiny1C::get_gain(Gain &gain) {
	uint16_t value;
	if (!get_param(PARAM_GAIN, value))
		return false;
	gain = value == 0 ? GAIN_LOW : GAIN_HIGH;
	return true;
}
