#pragma once
#include "die_reader.h"

// Captures a frame and runs it through the die-reading pipeline. Shared
// between the serial 'r' command (main.cpp) and the web /read endpoint
// (web_server.cpp) so there's exactly one capture+detect code path.
TwoDiceReading captureAndRead();

// More robust read for actual use: turns the onboard flash LED on for
// consistent lighting, takes `samples` captures in a row, and returns the
// (die1,die2) pip-count pair most of them agreed on as a unit - a single
// capture can occasionally misread (a partial reflection, a moment of
// camera/WiFi radio contention, a die still settling), so voting across a
// few frames smooths that out. samples/agreeingSamples on the result show
// how confident the vote was (e.g. 4/5 vs 5/5).
TwoDiceReading readDiceVoted(int samples = 5);

// Shared "latest result" state: every completed read (manual button press
// or automatic roll detection) is published here with an incrementing
// sequence number, so the web page can poll /latest and pick up automatic
// results without needing to have pressed anything itself.
extern TwoDiceReading lastAutoReading;
extern uint32_t autoReadingSeq;
void publishReading(const TwoDiceReading &r);

// JPEG-encodes the frame the last read was based on, for the web page. The
// caller must free() *jpg. Returns false if nothing has been read yet.
bool encodeLastFrame(uint8_t **jpg, size_t *len);

// Watches the camera for a roll (motion, then the dice going still again)
// and automatically runs a voted read when it sees one - call once per
// loop() iteration; it schedules its own checks internally, so calling it
// often is fine. Disabled via rollWatchEnabled (e.g. from the web UI) to
// pause it, without needing to stop calling this.
void rollWatchLoop();
extern bool rollWatchEnabled;

// Persists the current adaptiveOffset/adaptiveRadius/exposure/
// ledBrightness tuning to flash (see loadTuningConfig() in main.cpp,
// called once at boot) so it survives a power cycle - call after changing
// any of them.
void saveTuningConfig();

// Restores the detection settings in the web UI's Tuning panel to their
// compiled-in defaults
// and persists it - see resetTuningToDefaults() in main.cpp.
void resetTuningToDefaults();

// Flash LED brightness (0-255), driven via PWM rather than a plain on/off
// - see setLedBrightness() in main.cpp for why (overexposure/blooming at
// full brightness).
extern uint8_t ledBrightness;
void setLedBrightness(uint8_t value);

// URL every completed valid reading is GET-reported to (e.g. smart-catanv2's
// /setDice endpoint) - see postDiceResult() in main.cpp. The "dice1="/
// "dice2=" values in this string are substituted with the actual reading
// before each request.
extern String apiEndpoint;

// Default sample count for a voted read (1-15) - used by both the manual
// "Read dice" web button and the automatic roll-detection watcher unless
// overridden per-request via /read?samples=.
extern uint8_t readSamples;

// How often the roll-detection watcher checks the camera, in milliseconds
// (e.g. 1000 = 1fps) - see rollWatchLoop() in main.cpp.
extern uint16_t watchIntervalMs;

// Battery mode: deep-sleeps between rolls, waking on a touch button (see
// BATTERY_WAKE_GPIO in main.cpp), instead of watching continuously - call
// batteryModeLoop() once per loop() iteration; it's a no-op unless
// batteryModeEnabled is set (e.g. via setBatteryModeEnabled(), which also
// turns rollWatchEnabled on, since battery mode depends entirely on it to
// catch a roll during its brief awake window).
extern bool batteryModeEnabled;
void setBatteryModeEnabled(bool enabled);
void batteryModeLoop();

// Resets battery mode's idle timer - call from any web handler that
// indicates someone actually has the UI open right now (see web_server.cpp),
// so the board won't fall asleep out from under an open page/mid-interaction.
// Harmless no-op when battery mode is off.
void noteWebActivity();
