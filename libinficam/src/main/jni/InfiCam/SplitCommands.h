#ifndef INFICAM_SPLITCOMMANDS_H
#define INFICAM_SPLITCOMMANDS_H

/*
 * Commands for the cameras that send split frames (picture and temperatures in one frame).
 * They can take seconds, so only use this from a worker thread, and from one thread at a time.
 */
class SplitCommands {
public:
	enum Gain { GAIN_LOW = 0, GAIN_HIGH = 1 }; /* Low gain is the high temperature range. */

	virtual ~SplitCommands() = default;

	/* Wait for the camera to respond, then disable its own emissivity etc. corrections. */
	virtual bool init() = 0;
	virtual bool shutter_calibration() = 0;
	virtual bool set_gain(Gain gain) = 0;
	virtual bool get_gain(Gain &gain) = 0;
};

#endif //INFICAM_SPLITCOMMANDS_H
