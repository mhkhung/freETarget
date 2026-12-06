/*----------------------------------------------------------------
 *
 * wall_clock.h
 *
 * Time of day for the shot time stamps
 *
 *----------------------------------------------------------------
 *
 * The board has no battery backed clock, so the time of day is lost
 * at every power off.  It is set again from one of two sources:
 *
 *   NTP     On a joined WiFi network the target asks pool.ntp.org
 *           (see esp01_ntp()) at power up and every 10 minutes
 *           after that.  NTP always wins.
 *
 *   Client  {"TIME": <Unix seconds>} from a client.  Only accepted
 *           if the clock has not been set yet in this power up.
 *
 * Each score says which source its time came from, so a result
 * whose time came from a client can be told apart.  The same rules
 * and messages as the ESP32 target.
 *
 *--------------------------------------------------------------*/
#ifndef _WALL_CLOCK_H_
#define _WALL_CLOCK_H_

#define CLOCK_NONE     0              // Not set since power up
#define CLOCK_NTP      1              // From a time server
#define CLOCK_CLIENT   2              // From {"TIME":...}

long          wall_clock_set(unsigned long unix_time, unsigned int ms, byte source); // unix_time.ms is now, returns the step in ms
unsigned long wall_clock_at(unsigned long ms);    // Unix time at millis() == ms, 0 if not set
byte          wall_clock_source(void);            // CLOCK_xxx
long          wall_clock_rate(void);              // millis() is this many parts per million slow (+) or fast (-)
const char*   wall_clock_source_name(byte source);// "ntp", "client" or "none"
unsigned long wall_clock_earliest(void);          // A day before the firmware was built
void          wall_clock_from_client(int x);      // {"TIME":...} command, the time is in json_long
void          wall_clock_show(char* s);           // The CLOCK line of {"ECHO":0}

extern long   json_long;                          // Last 32 bit JSON value read

#endif
