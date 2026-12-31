#ifndef INFICAM_TINY2C_H
#define INFICAM_TINY2C_H

#include "SplitCommands.h"
#include "UVCDevice.h"

#include <atomic>
#include <cstdint>

/*
 * Command channel of the InfiRay Tiny2C module (AC020 chip), used in the AMPBANK M256 (3474:4321).
 *
 * Commands are 18 bytes: 3 for the opcode, one unused, parameters, the response length at 12 and
 * a CRC16 at 16. The transport is the same as in
 * https://github.com/jvdillon/p3-ir-camera/blob/main/P3_PROTOCOL.md but not all opcodes are.
 *
 * Every wait is abandoned as soon as keep_going turns false.
 */
class Tiny2C : public SplitCommands {
	UVCDevice &dev;
	const std::atomic_bool &keep_going;

	bool wait_done(int timeout_ms);
	bool command(uint8_t op0, uint8_t op1, uint8_t op2, uint8_t param, int timeout_ms,
				 uint8_t *response = nullptr);

public:
	Tiny2C(UVCDevice &dev, const std::atomic_bool &keep_going) : dev(dev), keep_going(keep_going) {}

	bool init() override;
	bool shutter_calibration() override;
	bool set_gain(Gain gain) override;
	bool get_gain(Gain &gain) override;
};

#endif //INFICAM_TINY2C_H
