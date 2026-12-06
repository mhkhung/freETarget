/*
 * Runs the Arduino wall_clock.ino on a computer.
 *
 *   - Dates both ways, against the computer's own gmtime()/timegm()
 *   - A client's {"TIME":...} only sets a clock nothing has set, and
 *     not to before the firmware was built; NTP always wins
 *   - A shot from before the clock was set gets the time from before
 *   - The reply to {"TIME":...} and the CLOCK line of ECHO
 */
#include <time.h>
#include "arduino_stub.h"

std::string serial_out;
SerialStub  Serial, Serial2, Serial3;

#include "freETarget.h"
#include "diag_tools.h"
#include "wall_clock.h"

static unsigned long now_ms;
#undef  millis
#define millis() (now_ms)

bool do_dlt(unsigned int) { return false; }
static std::string sent;                        // What went to the PCs
void output_to_all(char* s) { sent += s; }
long json_long;

#include "clock_host.inc"                       // wall_clock.ino, see extract.py

static int failures;
#define CHECK(cond, ...) do { if ( !(cond) ) { failures++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while ( 0 )

static void client(long t)
{
  json_long = t;
  sent.clear();
  wall_clock_from_client(0);
}

int main(void)
{
  /*
   * Every day from 1970 to 2200 matches the computer's calendar
   */
  for ( unsigned long day = 0; day <= 84000; day++ )
  {
    time_t    t = (time_t)day * 86400;
    struct tm tm;
    gmtime_r(&t, &tm);
    unsigned int y, m, d;
    civil_from_days(day, &y, &m, &d);
    if ( y != (unsigned)tm.tm_year + 1900 || m != (unsigned)tm.tm_mon + 1 || d != (unsigned)tm.tm_mday
      || days_from_civil(tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday) != day )
    {
      CHECK(false, "day %lu: %04u-%02u-%02u, should be %04d-%02d-%02d", day, y, m, d, tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
      break;
    }
  }

  /*
   * The earliest time is the day before the build
   */
  struct tm build = {};
  strptime(__DATE__, "%b %d %Y", &build);
  unsigned long earliest = (unsigned long)timegm(&build) - 86400;
  CHECK(wall_clock_earliest() == earliest, "earliest %lu, should be %lu (%s)", wall_clock_earliest(), earliest, __DATE__);

  /*
   * Not set: TIME 0, CLOCK "not set", no time for a shot
   */
  now_ms = 5000;
  client(0);
  CHECK(sent == "\r\n{\"TIME\": 0, \"CLOCK\": \"none\"}\r\n", "not set: replied %s", sent.c_str());
  char line[128];
  wall_clock_show(line);
  CHECK(strcmp(line, "\"CLOCK\": \"not set\", \n\r") == 0, "not set: ECHO %s", line);
  CHECK(wall_clock_at(now_ms) == 0, "not set: time %lu", wall_clock_at(now_ms));

  /*
   * A time before the firmware was built is not the time of day
   */
  client(1000000);
  CHECK(wall_clock_source() == CLOCK_NONE, "too early: accepted");
  CHECK(sent.find("\"TIME\": 0") != std::string::npos, "too early: replied %s", sent.c_str());

  /*
   * A client sets it at 5.000 s: 2026-12-06 20:11:42 UTC
   */
  client(1796587902L);
  CHECK(wall_clock_source() == CLOCK_CLIENT, "client: not accepted");
  CHECK(sent == "\r\n{\"TIME\": 1796587902, \"CLOCK\": \"client\"}\r\n", "client: replied %s", sent.c_str());
  now_ms = 5000 + 3600999UL;                    // An hour later
  wall_clock_show(line);
  CHECK(strcmp(line, "\"CLOCK\": \"2026-12-06 21:11:42 UTC, from client\", \n\r") == 0, "client: ECHO %s", line);
  CHECK(wall_clock_at(4999) == 1796587901UL && wall_clock_at(1) == 1796587897UL, "shot before: %lu %lu", wall_clock_at(4999), wall_clock_at(1));

  /*
   * A second client cannot move it; NTP can, and then no client can
   */
  client(1796590000L);
  CHECK(wall_clock_at(5000) == 1796587902UL, "second client moved it to %lu", wall_clock_at(5000));
  wall_clock_set(1796591000UL, 750, CLOCK_NTP); // 1796591000.750 at now_ms
  CHECK(wall_clock_at(now_ms) == 1796591000UL && wall_clock_at(now_ms + 250) == 1796591001UL
     && wall_clock_at(now_ms - 751) == 1796590999UL, "NTP: %lu %lu %lu", wall_clock_at(now_ms), wall_clock_at(now_ms + 250), wall_clock_at(now_ms - 751));
  client(1796599999L);
  CHECK(wall_clock_source() == CLOCK_NTP && sent.find("\"TIME\": 1796591000, \"CLOCK\": \"ntp\"") != std::string::npos,
        "client after NTP: replied %s", sent.c_str());

  /*
   * millis() wraps after 49.7 days
   */
  now_ms = 0xFFFFFF00UL;
  wall_clock_set(1796587902UL, 0, CLOCK_NTP);
  CHECK(wall_clock_at(0x100UL) == 1796587902UL && wall_clock_at(0x100UL + 1000) == 1796587903UL, "wrap: %lu", wall_clock_at(0x100UL + 1000));

  /*
   * The rate: only from NTP answers 5 minutes apart, and not a 5 % one
   */
  wall_clock_src = CLOCK_NONE; wall_clock_ntp_valid = false; wall_clock_ppm = 0;
  now_ms = 1000;
  wall_clock_set(1796587900UL, 0, CLOCK_NTP);
  now_ms += 60000;                                          // A minute later, 0.5 s behind
  wall_clock_set(1796587960UL, 500, CLOCK_NTP);
  CHECK(wall_clock_rate() == 0, "rate from answers a minute apart: %ld", wall_clock_rate());
  now_ms += 600000;                                         // 10 minutes, 5 % off
  wall_clock_set(1796588590UL, 500, CLOCK_NTP);
  CHECK(wall_clock_rate() == 0, "5 %% rate accepted: %ld", wall_clock_rate());
  now_ms += 600000;                                         // 10 minutes, 4.38 s behind: 7300 ppm
  long step = wall_clock_set(1796589194UL, 880, CLOCK_NTP);
  CHECK(wall_clock_rate() == 7300 && step == 4380, "rate %ld ppm, step %ld ms", wall_clock_rate(), step);
  now_ms += 600000;
  CHECK(wall_clock_at(now_ms) == 1796589799UL, "corrected: %lu, should be 1796589799", wall_clock_at(now_ms));

  printf(failures ? "%d FAILED\n" : "PASS: Arduino wall clock (dates, client and NTP rules, shots before the clock was set)\n", failures);
  return failures != 0;
}
