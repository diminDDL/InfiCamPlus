#ifndef INFICAM_TINY1C_H
#define INFICAM_TINY1C_H

#include "SplitCommands.h"
#include "UVCDevice.h"

#include <atomic>
#include <cstdint>

/*
 * Command channel of the InfiRay Tiny1-C module behind a Realtek USB bridge
 * (P2 Pro, Topdon TC001 and similar).
 *
 * These cameras do not understand the "zoom" commands used by the T2/T3 series. They take 8 byte
 * command blocks through vendor control transfers instead. Protocol as documented by
 * https://github.com/LeoDJ/P2Pro-Viewer and others.
 *
 * Every wait is abandoned as soon as keep_going turns false.
 *
 * Only volatile settings are exposed. Never add the flash (0x82xx SPI) or reset opcodes here, they
 * can brick the camera.
 */
class Tiny1C : public SplitCommands {
	UVCDevice &dev;
	const std::atomic_bool &keep_going;

	bool wait_ready(int timeout_ms);
	bool wait_alive(int timeout_ms); /* Commands are only answered ~3s after the stream starts. */
	bool send_long(uint16_t cmd, uint16_t p1, uint32_t p2, uint32_t p4);

	enum Param { PARAM_EMISSIVITY = 3, PARAM_TRANSMITTANCE = 4, PARAM_GAIN = 5 };
	static const int UNITY = 128; /* 1.0 for emissivity and transmittance. */
	bool set_param(Param id, uint16_t value);
	bool get_param(Param id, uint16_t &value);

public:
	Tiny1C(UVCDevice &dev, const std::atomic_bool &keep_going) : dev(dev), keep_going(keep_going) {}

	bool init() override;
	bool shutter_calibration() override;
	bool set_gain(Gain gain) override;
	bool get_gain(Gain &gain) override;
};

#endif //INFICAM_TINY1C_H
