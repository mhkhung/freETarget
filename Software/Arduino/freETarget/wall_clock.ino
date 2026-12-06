/*----------------------------------------------------------------
 *
 * wall_clock.ino
 *
 * Time of day for the shot time stamps
 *
 *----------------------------------------------------------------
 *
 * See wall_clock.h.  The time is kept as the Unix time at one
 * reading of millis(), so a shot only has to remember millis() when
 * it is captured (in the timer interrupt) and is turned into a time
 * of day when it is sent.
 *
 * millis() comes from the board's oscillator, which can be well off
 * (one target lost 0.44 s a minute, 0.73 %).  Two NTP answers far
 * enough apart show how far off, and the difference is taken out of
 * every reading after that.
 *
 *--------------------------------------------------------------*/
#include "freETarget.h"
#include "wall_clock.h"

static int64_t       wall_clock_unix_ms;          // Unix time in ms ...
static unsigned long wall_clock_ms;               // ... at this millis()
static byte          wall_clock_src = CLOCK_NONE; // Where the time came from
static long          wall_clock_ppm;              // millis() runs this many parts per million slow (+) or fast (-)
static int64_t       wall_clock_ntp_unix_ms;      // The last NTP answer ...
static unsigned long wall_clock_ntp_millis;       // ... and millis() when it came
static bool          wall_clock_ntp_valid;        // TRUE once there has been an NTP answer

#define WALL_CLOCK_RATE_MIN  (5UL * 60UL * 1000UL) // NTP answers closer together than 5 minutes don't show the rate
#define WALL_CLOCK_RATE_MAX  30000L               // An oscillator 3 % off is a bad answer, not the oscillator

/*----------------------------------------------------------------
 *
 * function: days_from_civil
 *
 * brief:    Days from 1970-01-01 to a date
 *
 * return:   Number of days
 *
 *----------------------------------------------------------------
 *
 * Howard Hinnant's algorithm, for dates from 1970 on.
 *
 *--------------------------------------------------------------*/
static unsigned long days_from_civil(unsigned int y, unsigned int m, unsigned int d)
{
  unsigned long era, yoe, doy, doe;

  if ( m <= 2 )
  {
    y--;
  }
  era = y / 400;
  yoe = y - era * 400;                                  // [0, 399]
  doy = (153UL * ((m > 2) ? (m - 3) : (m + 9)) + 2) / 5 + d - 1;  // [0, 365]
  doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;          // [0, 146096]
  return era * 146097UL + doe - 719468UL;
}

/*----------------------------------------------------------------
 *
 * function: civil_from_days
 *
 * brief:    The date of a day counted from 1970-01-01
 *
 * return:   Year, month (1-12) and day (1-31)
 *
 *--------------------------------------------------------------*/
static void civil_from_days(unsigned long z, unsigned int* y, unsigned int* m, unsigned int* d)
{
  unsigned long era, doe, yoe, doy, mp;

  z += 719468UL;
  era = z / 146097UL;
  doe = z - era * 146097UL;                             // [0, 146096]
  yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365; // [0, 399]
  doy = doe - (365 * yoe + yoe / 4 - yoe / 100);        // [0, 365]
  mp  = (5 * doy + 2) / 153;                            // [0, 11]
  *d  = doy - (153 * mp + 2) / 5 + 1;
  *m  = (mp < 10) ? (mp + 3) : (mp - 9);
  *y  = yoe + era * 400 + ((*m <= 2) ? 1 : 0);
}

/*----------------------------------------------------------------
 *
 * function: wall_clock_earliest
 *
 * brief:    The earliest time that can be right
 *
 * return:   Unix time of the day before the firmware was built
 *
 *----------------------------------------------------------------
 *
 * A time before the firmware existed is a client with no clock of
 * its own (or a bad answer), not the time of day.
 *
 *--------------------------------------------------------------*/
unsigned long wall_clock_earliest(void)
{
  static const char months[] PROGMEM = "JanFebMarAprMayJunJulAugSepOctNovDec";
  char              date[12];
  unsigned int      m, d, y;

  strcpy_P(date, PSTR(__DATE__));                       // "Dec  6 2026"

  for ( m = 0; m != 12; m++ )
  {
    if ( (pgm_read_byte(&months[m*3])   == date[0])
      && (pgm_read_byte(&months[m*3+1]) == date[1])
      && (pgm_read_byte(&months[m*3+2]) == date[2]) )
    {
      break;
    }
  }
  d = atoi(&date[4]);
  y = atoi(&date[7]);
  return (days_from_civil(y, m + 1, d) - 1) * 86400UL;
}

/*----------------------------------------------------------------
 *
 * function: wall_clock_unix_ms_at
 *
 * brief:    The time of day at a reading of millis(), in ms
 *
 * return:   Unix time in ms (the clock must be set)
 *
 *--------------------------------------------------------------*/
static int64_t wall_clock_unix_ms_at(unsigned long ms)
{
  int32_t dt;                                           // ms of millis() after the clock was set

  dt = (int32_t)(ms - wall_clock_ms);                   // millis() is 32 bits and wraps after 49.7 days
  return wall_clock_unix_ms + dt + (int64_t)dt * wall_clock_ppm / 1000000L;
}

/*----------------------------------------------------------------
 *
 * function: wall_clock_set
 *
 * brief:    Set the time of day
 *
 * return:   How far the clock was moved (ms), 0 if it was not set
 *
 *----------------------------------------------------------------
 *
 * An NTP answer at least WALL_CLOCK_RATE_MIN after the last one
 * also measures how fast millis() runs.
 *
 *--------------------------------------------------------------*/
long wall_clock_set
(
  unsigned long unix_time,                              // Time of day, seconds
  unsigned int  ms,                                     // and milliseconds, is now
  byte          source                                  // CLOCK_xxx
)
{
  unsigned long now;                                    // millis() now
  unsigned long local;                                  // millis() since the last NTP answer
  int64_t       t;                                      // The new time in ms
  int64_t       ppm;
  long          step;                                   // How far the clock moves

  now = millis();
  t = (int64_t)unix_time * 1000 + ms;
  step = 0;
  if ( wall_clock_src != CLOCK_NONE )
  {
    step = (long)(t - wall_clock_unix_ms_at(now));
  }

  if ( source == CLOCK_NTP )
  {
    local = now - wall_clock_ntp_millis;
    if ( wall_clock_ntp_valid && (local >= WALL_CLOCK_RATE_MIN) )
    {
      ppm = ((t - wall_clock_ntp_unix_ms) - (int64_t)local) * 1000000L / (int64_t)local;
      if ( (ppm <= WALL_CLOCK_RATE_MAX) && (ppm >= -WALL_CLOCK_RATE_MAX) )
      {
        wall_clock_ppm = (long)ppm;
      }
    }
    wall_clock_ntp_unix_ms = t;
    wall_clock_ntp_millis  = now;
    wall_clock_ntp_valid   = true;
  }

  wall_clock_unix_ms = t;
  wall_clock_ms      = now;
  wall_clock_src     = source;
  return step;
}

/*----------------------------------------------------------------
 *
 * function: wall_clock_at
 *
 * brief:    The time of day at a reading of millis()
 *
 * return:   Unix time, or 0 if the clock is not set
 *
 *----------------------------------------------------------------
 *
 * A shot captured before the clock was set gets the time from
 * before it was set.
 *
 *--------------------------------------------------------------*/
unsigned long wall_clock_at(unsigned long ms)
{
  if ( wall_clock_src == CLOCK_NONE )
  {
    return 0;
  }
  return (unsigned long)(wall_clock_unix_ms_at(ms) / 1000);
}

long wall_clock_rate(void)
{
  return wall_clock_ppm;
}

byte wall_clock_source(void)
{
  return wall_clock_src;
}

const char* wall_clock_source_name(byte source)
{
  switch ( source )
  {
    case CLOCK_NTP:
      return "ntp";
    case CLOCK_CLIENT:
      return "client";
    default:
      return "none";
  }
}

/*----------------------------------------------------------------
 *
 * function: wall_clock_from_client
 *
 * brief:    {"TIME": <Unix seconds>} from a client
 *
 * return:   Nothing
 *
 *----------------------------------------------------------------
 *
 * Accepted only if nothing has set the clock yet, so that a client
 * cannot override NTP or another client, and only if it is not
 * before the firmware was built.  {"TIME":0} only reports.
 *
 * Reply:  {"TIME": 1796587902, "CLOCK": "ntp"}   ("TIME": 0 if not set)
 *
 *--------------------------------------------------------------*/
void wall_clock_from_client(int x)
{
  unsigned long t;
  char          str[64];

  t = (unsigned long)json_long;
  if ( t != 0 )
  {
    if ( wall_clock_src != CLOCK_NONE )
    {
      if ( DLT(DLT_INFO) )
      {
        Serial.print(T("{\"TIME\":")); Serial.print(t); Serial.print(T("} ignored, the clock was set by ")); Serial.print(wall_clock_source_name(wall_clock_src));
      }
    }
    else if ( t < wall_clock_earliest() )
    {
      if ( DLT(DLT_INFO) )
      {
        Serial.print(T("{\"TIME\":")); Serial.print(t); Serial.print(T("} ignored, the time is too early"));
      }
    }
    else
    {
      wall_clock_set(t, 0, CLOCK_CLIENT);
      if ( DLT(DLT_INFO) )
      {
        Serial.print(T("Clock set by a client: ")); Serial.print(t);
      }
    }
  }

  sprintf_P(str, PSTR("\r\n{\"TIME\": %lu, \"CLOCK\": \"%s\"}\r\n"), wall_clock_at(millis()), wall_clock_source_name(wall_clock_src));
  output_to_all(str);
  return;
}

/*----------------------------------------------------------------
 *
 * function: wall_clock_show
 *
 * brief:    The CLOCK line of {"ECHO":0}
 *
 * return:   The line in s
 *
 *--------------------------------------------------------------*/
void wall_clock_show(char* s)
{
  unsigned long t;
  unsigned int  y, m, d;

  if ( wall_clock_src == CLOCK_NONE )
  {
    sprintf_P(s, PSTR("\"CLOCK\": \"not set\", \n\r"));
    return;
  }

  t = wall_clock_at(millis());
  civil_from_days(t / 86400UL, &y, &m, &d);
  t %= 86400UL;
  sprintf_P(s, PSTR("\"CLOCK\": \"%04u-%02u-%02u %02u:%02u:%02u UTC, from %s\", \n\r"),
            y, m, d, (unsigned int)(t / 3600), (unsigned int)((t / 60) % 60), (unsigned int)(t % 60),
            wall_clock_source_name(wall_clock_src));
  return;
}
