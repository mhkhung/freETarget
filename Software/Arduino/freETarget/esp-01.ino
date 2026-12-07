/*----------------------------------------------------------------
 *
 * esp01.ino
 *
 * WiFi Driver for esp01
 * 
 *-----------------------------------------------------------------
 *
 * Refer to the command set which can be found at 
 * 
 * https://www.espressif.com/sites/default/files/documentation/4a-esp8266_at_instruction_set_en.pdf
 * 
 * The WiFi software somewhat convoluted.
 * 
 * In order to simplify operation in the field, each freETarget 
 * is a WiFi station.  The target is assigned an SSID corresponding 
 * to the name of the target, ex FET-WODEN.  This helps to link up 
 * the WiFI to the target.
 * 
 * Each esp01 is a server so that the PC connects to it over 
 * IP address 192.168.10.9:1090
 * 
 * Unfortunatly as a server, each ESP expects to see more than one
 * connection, so a transparent or passthrought mode is not possible.
 * Instead the incoming messages are tagged with a connection number
 * and outgoign messages are prepended with a connection number.
 * 
 * Thus the function esp01_receive constantly listens on the serial
 * port, parses the input and saves only the message to a 
 * circular buffer that is used later on by the application.
 * 
 * On output, the function esp01_send tells the esp01 to expect a 
 * very long null-terminated message.  The regular Serial.send()
 * messages are then used to send the body of the message and at 
 * the end esp01_send() inserts the null and kicks off the 
 * transmission.
 * 
 *---------------------------------------------------------------*/
#include "json.h"
#include "token.h"
#include "wall_clock.h"

/*
 * Function Prototypes
 */
static bool esp01_esp01_waitOK(unsigned int trace_on,unsigned int max_wait);   // Wait for an OK to come back
static void esp01_flush(void);          // Flush any pending messages
static bool esp01_join(void);           // Join json_wifi_ssid
static void esp01_start_AP(void);       // Be the access point FET-<name>
static void esp01_print_escaped(char* s); // Send an SSID or password inside an AT command
static void esp01_start_mDNS(void);     // Answer to FET-<name>.local
static bool esp01_wait_for(const char* pattern, unsigned int max_wait); // Wait for a fixed reply (pattern in flash)
static unsigned long esp01_ntp(unsigned int* ms); // Ask pool.ntp.org for the time of day
static void esp01_set_time(unsigned int dlt);  // Set the time of day from pool.ntp.org
static int esp01_ntp_read(void);         // Read an NTP/AT byte, preserving unrelated client traffic
static void esp01_ntp_defer(char ch);
static void esp01_ntp_frame(void);
static void esp01_ntp_finish(void);

/*
 * Local Variables
 */
static volatile unsigned long wdt_tick; // Watchdog timer tick
static bool esp01_present = false;      // TRUE if the esp 01 is installed
static bool esp01_known = false;        // The state of the ESP is not known
static bool esp01_first = true;         // Start the first time through
static bool esp01_station = false;      // TRUE if joined json_wifi_ssid, FALSE if FET-<name>
static bool esp01_mDNS = false;         // TRUE if answering to FET-<name>.local
static volatile unsigned long esp01_ntp_tick; // Time to the next time of day check
static unsigned int esp01_ntp_failures; // Time of day checks failed in a row
static volatile unsigned long esp01_resend_tick; // Wait after a PC connects
static int  esp01_resend_link = -1;     // The PC that connected, waiting for the shots it missed
static unsigned long esp01_session_ms;  // millis() when the PC connected: later shots are its session's

// During an NTP exchange, keep client frames for esp01_receive().  Do not
// run its connection callbacks here: they send AT commands of their own.
#define NTP_DEFER_SIZE 256
static char esp01_deferred[NTP_DEFER_SIZE];
static unsigned int esp01_deferred_in, esp01_deferred_out;
static bool esp01_ntp_active;
static bool esp01_ntp_overflow;         // A client frame did not fit and was dropped
static unsigned int esp01_deferred_frame; // Where the frame being deferred starts
static bool esp01_ntp_dropping;         // Dropping the rest of that frame
static char esp01_ntp_prefix[24];
static unsigned int esp01_ntp_prefix_len, esp01_ntp_prefix_out;
static unsigned int esp01_ntp_payload;
static bool esp01_ntp_forward, esp01_ntp_client;
static bool esp01_receiving;             // A client frame is split across serial reads

static char esp01_in_queue[32];         // Place to store incoming characters
static int  esp01_in_ptr;               // Queue in pointer
static int  esp01_out_ptr;              // Queue out pointer

static bool esp01_connect[esp01_N_CONNECT]; // Set to true when a client (0-3) connects
#define esp01_MAX_WAITOK  (ONE_SECOND * 2)  // 2000 milliseconds
/*----------------------------------------------------------------
 *
 * function: void esp01_init
 *
 * brief: Initialize the esp01
 * 
 * return: esp_present - set to TRUE if an esp01 is on the board
 *
 *----------------------------------------------------------------
 *   
 * The function outputs a series of AT commands to the port to 
 * 
 * Set the part as a WiFi Server
 *    The SSID is set up as FET-<name>
 *    The freETarget IP address is 192.169.10.9
 *    The freETarget port is 1090
 *    The connecting PC will be assigned address 192.168.10.8
 *    
 * Open a port for connection
 * 
 * IMPORTANT
 * 
 * The init function does not set the pass through mode.  This
 * is done by a separate call to esp01_passthrough();
 * 
 * Network Settings
 * 
 * json_wifi_ssid given:
 *    Connect to this SSID
 *    use it's DHCP server
 *    If it can't be joined, do as for json_wifi_ssid empty
 *
 * json_wifi_ssid empty:
 *    I am the SSID
 *    I am the DHCP server
 *    Use 192.168.10.9 as my IP address
 *   
 *--------------------------------------------------------------*/
void esp01_init(void)
{  
  if ( DLT(DLT_CRITICAL) ) 
  {
    Serial.print(T("esp01_init()"));
  }
  
  timer_new(&wdt_tick, 0);                    // Setup the timers in-case it is needed for diagnostics later
  
  if ( json_token != TOKEN_WIFI )             // The connector is used for token ring
  {
    if ( DLT(DLT_CRITICAL) ) 
    {
      Serial.print(T("In Token Ring mode. esp01 not available"));
    }
    return;
  }
  
  esp01_first = true;                         // First time through
  esp01_deferred_in = esp01_deferred_out = 0;
  esp01_resend_link = -1;
  esp01_known = true;                         // Assume that one exists
  esp01_reset();
  esp01_flush();
  
/*
 * Determine if the esp01 is attached to the Accessory Connector
 */
  if (esp01_is_present() == false )
  {
    if ( DLT(DLT_CRITICAL) ) 
    {
      Serial.print(T("esp01: Not Found"));
    }
    return;                                     // No hardware installed, nothing to do
  }

  if ( DLT(DLT_CRITICAL) )
  {
    Serial.print(T("esp01: Present"));
  }
  
  
/*
 * There is an esp01 on the freETarget.  We need to program it
 */
  AUX_SERIAL.print(T("ATE0\r\n"));                   // Turn off echo (don't use it)
  if ( (esp01_waitOK(0,esp01_MAX_WAITOK) == false) && DLT(DLT_CRITICAL) )
  {
    Serial.print(T("esp01: Failed ATE0"));
  }

  AUX_SERIAL.print(T("AT+RFPOWER=80\r\n"));          // Set max power
  if ( (esp01_waitOK(0,esp01_MAX_WAITOK) == false) && DLT(DLT_CRITICAL))
  {
    Serial.print(T("esp01: Failed AT+RFPOWER=80"));  
  } 

  esp01_flush();
/*
 * Join the SSID if one is defined.  If there is none, or it can't be
 * joined, become the access point FET-<name> at 192.168.10.9 so that
 * the target can still be reached.
 */
  esp01_station = false;
  if ( *json_wifi_ssid != 0 )
  {
    esp01_station = esp01_join();
    if ( (esp01_station == false) && DLT(DLT_CRITICAL) )
    {
      Serial.print(T("esp01: Could not join ")); Serial.print(json_wifi_ssid); Serial.print(T(", starting FET-")); Serial.print(namesensor[json_name_id]); Serial.print(T(" at 192.168.10.9 instead"));
    }
  }

  if ( esp01_station == false )
  {
    esp01_start_AP();
  }

/*
 * Other operating settings
 */
/*
  AUX_SERIAL.print(T("AT+CIPMODE=0\r\n"));           // Normal Transmission Mode
  if ( (esp01_waitOK(1,esp01_MAX_WAITOK) == false ) && DLT(DLT_CRITICAL) )
  {
    Serial.print(T("esp01: Failed AT+CIPMODE=0"));
  }
*/  
  AUX_SERIAL.print(T("AT+CIPMUX=1\r\n"));           // Allow multiple connections
  if ( (esp01_waitOK(0,esp01_MAX_WAITOK * 10) == false ) && DLT(DLT_CRITICAL) )
  {
    Serial.print(T("esp01: Failed AT+CIPMUX=1"));
  }

/*
 * On a joined network, ask for the time of day.  Before the server
 * is started, so that no PC can be using the UDP link.
 */
  esp01_ntp_failures = 0;
  if ( esp01_station )
  {
    esp01_set_time(DLT_CRITICAL);
  }

  AUX_SERIAL.print(T("AT+CIPSERVER=1,1090\r\n"));   // Turn on the server and listen on port 1090
  if ( (esp01_waitOK(0,esp01_MAX_WAITOK) == false ) && DLT(DLT_CRITICAL) )
  {
    Serial.print(T("esp01: Failed AT+CIPSERVER=1,1090"));
  }
  
  AUX_SERIAL.print(T("AT+CIPSTO=7000\r\n"));        // Set the server time out
  if ( (esp01_waitOK(0,esp01_MAX_WAITOK) == false ) && DLT(DLT_CRITICAL) )
  {
    Serial.print(T("esp01: Failed AT+CIPSTO=7000"));
  }

/*
 * On a joined network the address comes from the router, so also
 * answer to FET-<name>.local.  The esp01 does mDNS as a station only;
 * as FET-<name> the address is always 192.168.10.9.
 */
  esp01_mDNS = false;
  if ( esp01_station )
  {
    AUX_SERIAL.print(T("AT+SLEEP=0\r\n"));          // Stay awake.  Modem sleep misses mDNS queries and adds ~150 ms to every reply
    if ( (esp01_waitOK(0,esp01_MAX_WAITOK) == false) && DLT(DLT_CRITICAL) )
    {
      Serial.print(T("esp01: Failed AT+SLEEP=0"));
    }
    esp01_start_mDNS();
  }

/*
 * All done, return
 */
  if ( DLT(DLT_CRITICAL) )
  {
    Serial.print(T("esp01: Initialization complete"));
  }

  return;
}

/*----------------------------------------------------------------
 *
 * function: esp01_join
 *
 * brief:    Join the SSID in json_wifi_ssid as a station
 *
 * return:   TRUE if joined and an IP address was received
 *
 *----------------------------------------------------------------
 *
 * The esp01 gives up on its own after about 15 seconds and says
 * FAIL.  esp01_JOIN_WAIT covers it saying nothing at all.
 *
 *--------------------------------------------------------------*/
static bool esp01_join(void)
{
  if ( DLT(DLT_CRITICAL) )
  {
    Serial.print(T("esp01: Joining ")); Serial.print(json_wifi_ssid);
  }

  AUX_SERIAL.print(T("AT+CWMODE_DEF=1\r\n"));        // We want to be in Station Mode
  if ( esp01_waitOK(0,esp01_MAX_WAITOK) == false )
  {
    if ( DLT(DLT_CRITICAL) )
    {
      Serial.print(T("esp01: Failed AT+CWMODE_DEF=1"));
    }
    return false;
  }

  AUX_SERIAL.print(T("AT+CWJAP_DEF=\""));
  esp01_print_escaped(json_wifi_ssid);
  AUX_SERIAL.print(T("\",\""));
  esp01_print_escaped(json_wifi_pwd);
  AUX_SERIAL.print(T("\"\r\n"));
  if ( esp01_waitOK(1, esp01_JOIN_WAIT) == false )
  {
    if ( DLT(DLT_CRITICAL) )
    {
      Serial.print(T("esp01: Failed AT+CWJAP_DEF=\"")); Serial.print(json_wifi_ssid); Serial.print(T("\",\"<password>\""));
    }
    return false;
  }

  return true;
}

/*----------------------------------------------------------------
 *
 * function: esp01_start_AP
 *
 * brief:    Be the access point FET-<name> at 192.168.10.9
 *
 * return:   None
 *
 *----------------------------------------------------------------
 *
 * The esp01 is the DHCP server and gives the PC 192.168.10.x
 *
 *--------------------------------------------------------------*/
static void esp01_start_AP(void)
{
  if ( DLT(DLT_CRITICAL) )
  {
    Serial.print(T("esp01: Configuring as an SSID"));
  }

  AUX_SERIAL.print(T("AT+CWMODE_DEF=2\r\n"));        // We want to be a soft access point
  if ( (esp01_waitOK(0,esp01_MAX_WAITOK) == false) && DLT(DLT_CRITICAL) )
  {
    Serial.print(T("esp01: Failed AT+CWMODE_DEF=2"));
  }

  AUX_SERIAL.print(T("AT+CWSAP_DEF=\"FET-")); AUX_SERIAL.print(namesensor[json_name_id]); AUX_SERIAL.print(T("\",\"NA\",")); AUX_SERIAL.print(json_wifi_channel); AUX_SERIAL.print(T(",0\r\n"));
  if ( (esp01_waitOK(0,esp01_MAX_WAITOK) == false) && DLT(DLT_CRITICAL) )
  {
    Serial.print(T("esp01: Failed AT+CWSAP_DEF=\"FET-")); Serial.print(namesensor[json_name_id]); Serial.print(T("\",\"NA\",")); Serial.print(json_wifi_channel); Serial.print(T(",0\r\n"));
  }

  AUX_SERIAL.print(T("AT+CIPAP_DEF=\"192.168.10.9\",\"192.168.10.9\"\r\n")); // Set the freETarget IP to 192.168.10.9
  if ( (esp01_waitOK(0,esp01_MAX_WAITOK) == false) && DLT(DLT_CRITICAL) )
  {
    Serial.print(T("\r\nesp01: Failed AT+CIPAP_DEF=\"192.168.10.9\",\"192.168.10.9\""));
  }

  AUX_SERIAL.print(T("AT+CWDHCP_DEF=0,1\r\n"));      // DHCP turned on
  if ( (esp01_waitOK(0,esp01_MAX_WAITOK) == false ) && DLT(DLT_CRITICAL) )
  {
    Serial.print(T("esp01: Failed AT+CWDHCP_DEF=0,1"));
  }

  return;
}

/*----------------------------------------------------------------
 *
 * function: esp01_time_check
 *
 * brief:    Check the time of day every 10 minutes
 *
 * return:   None
 *
 *----------------------------------------------------------------
 *
 * The board's own clock can be off by half a second a minute, so
 * the time server is asked again every NTP_RECHECK, or after
 * NTP_RETRY if it did not answer (pool.ntp.org gives out another
 * server each time it is looked up).  loop() calls
 * this only while waiting for a shot with none waiting to be scored.
 *
 * The PCs stay connected: the time server has its own link (4).
 * While the target waits for the answer it preserves client frames
 * and connection events for the normal receiver.  After
 * NTP_MAX_FAILURES failures in a row (no
 * internet) it stops asking, so a range without internet does not
 * hold up the scores every 10 minutes.
 *
 *--------------------------------------------------------------*/
#define NTP_RECHECK      (10UL * 60UL * 1000UL) // Ask again every 10 minutes
#define NTP_RETRY        (60UL * 1000UL)        // or after a minute if there was no answer
#define NTP_MAX_FAILURES  3                     // Give up after this many in a row

void esp01_time_check(void)
{
  if ( (esp01_station == false)
    || (esp01_ntp_tick != 0)
    || (esp01_ntp_failures >= NTP_MAX_FAILURES) )
  {
    return;                             // Not now
  }

  esp01_receive();                      // Deal with anything waiting
  if ( esp01_receiving || (aux_spool_available() != 0) || (esp01_deferred_in != esp01_deferred_out) )
  {
    return;                             // Try again next time around
  }
  esp01_set_time(DLT_INFO);
  return;
}

/*----------------------------------------------------------------
 *
 * function: esp01_resend
 *
 * brief:    Send the shots no PC got
 *
 * return:   None
 *
 *----------------------------------------------------------------
 *
 * A shot fired while the PC is away (out of range, its WiFi dropped)
 * reaches no one.  send_shot() marks it owed, and it stays in record[]
 * for the next SHOT_STRING shots.  Owed shots go out, oldest first and
 * over WiFi only, when a PC connects again or before the next shot.
 *
 * The PC client starts a new session when it is connected by hand,
 * and asks for the VERSION first.  When it loses the link it connects
 * again by itself, in the same session, without asking.  So a PC that
 * connects gets its shots RESEND_WAIT later, unless it asks for the
 * VERSION first (esp01_new_session()): then the old shots are dropped
 * rather than put into its new session.
 *
 * Live shots fired during the wait are held too (USB still gets them at
 * once), so they go after the older ones.  The held and missed shots go
 * to every PC: none of them has these.
 *
 * A connecting PC gets the version line at once (the PC client waits
 * for it) and the settings after RESEND_WAIT.  Sending the settings
 * takes seconds, and esp01_send() throws away what comes in while it
 * sends: the client's VERSION request used to be lost that way.
 *
 *--------------------------------------------------------------*/
#define RESEND_WAIT  (5UL * ONE_SECOND) // A new session asks for VERSION within 1 s

bool esp01_resend_pending(void)
{
  return esp01_resend_link >= 0;
}

void esp01_resend
  (
  int connection                        // To this PC, or OUTPUT_EVERY_PC
  )
{
  unsigned int i, first, sent;
  shot_record_t* shot;

  if ( (connection == OUTPUT_EVERY_PC) && (esp01_resend_link >= 0) )
  {
    return;                             // A PC just connected: see if it starts a new session
  }

  sent = 0;
  first = this_shot;                    // The oldest shot
  for (i=0; i != SHOT_STRING; i++)
  {
    shot = &record[(first + i) % SHOT_STRING];
    if ( shot->owed == false )
    {
      continue;
    }
    if ( (connection == OUTPUT_EVERY_PC) ? (esp01_connected() == false) : (esp01_connect[connection] == false) )
    {
      break;                            // No one to send it to
    }
    output_wifi_only(connection);       // USB and the display have it already
    output_begin();
    if ( shot->sent == SENT_SCORE )
    {
      send_score(shot);
    }
    else
    {
      send_miss(shot);
    }
    output_end();
    output_wifi_only(OUTPUT_EVERYWHERE);
    if ( output_reached_wifi() == false )
    {
      break;                            // Lost the PC again: next time
    }
    shot->owed = false;
    sent++;
  }

  if ( (sent != 0) && DLT(DLT_CRITICAL) )
  {
    Serial.print(T("\r\nesp01: Sent ")); Serial.print(sent); Serial.print(T(" shots the PC missed\r\n"));
  }
  return;
}

/*
 * From loop(), with no shot waiting: RESEND_WAIT after a PC connects,
 * send the settings and the shots it missed
 */
void esp01_resend_check(void)
{
  if ( (esp01_resend_link < 0) || (esp01_resend_tick != 0) )
  {
    return;                             // Not now
  }
  esp01_resend_link = -1;
  show_echo();                          // Send out the settings
  esp01_resend(OUTPUT_EVERY_PC);        // No PC has these: shots held during the wait
  return;                               // went to none, not only the one connecting
}

/*
 * {"VERSION":..} came in.  If a PC just connected, it is starting a
 * new session: the shots before it don't belong there
 */
void esp01_new_session(void)
{
  unsigned int i, dropped;

  if ( esp01_resend_link < 0 )
  {
    return;                             // Not just after a connection
  }

  dropped = 0;
  for (i=0; i != SHOT_STRING; i++)
  {
    if ( record[i].owed                 // Shot numbers restart (rapid fire) and TEST 29 is always 99,
      && ((long)(record[i].shot_ms - esp01_session_ms) < 0) ) // so go by when it was fired
    {
      record[i].owed = false;
      dropped++;
    }
  }
  if ( (dropped != 0) && DLT(DLT_CRITICAL) )
  {
    Serial.print(T("\r\nesp01: New session, ")); Serial.print(dropped); Serial.print(T(" earlier shots not sent\r\n"));
  }
  return;
}

/*----------------------------------------------------------------
 *
 * function: esp01_set_time
 *
 * brief:    Set the time of day from pool.ntp.org
 *
 * return:   None
 *
 *--------------------------------------------------------------*/
static void esp01_set_time
(
  unsigned int dlt                      // Trace level for a good answer
)
{
  unsigned long ntp_time;               // Time of day from the time server
  unsigned int  ntp_ms;                 // and its milliseconds
  long          step;                   // How far the clock moved

  ntp_time = esp01_ntp(&ntp_ms);
  if ( ntp_time >= wall_clock_earliest() )
  {
    timer_new(&esp01_ntp_tick, NTP_RECHECK);
    esp01_ntp_failures = 0;
    step = wall_clock_set(ntp_time, ntp_ms, CLOCK_NTP);
    if ( DLT(dlt) )
    {
      Serial.print(T("esp01: Time of day from pool.ntp.org: ")); Serial.print(ntp_time);
      Serial.print(T(", moved ")); Serial.print(step); Serial.print(T(" ms, clock rate ")); Serial.print(wall_clock_rate()); Serial.print(T(" ppm"));
    }
  }
  else
  {
    timer_new(&esp01_ntp_tick, NTP_RETRY);
    esp01_ntp_failures++;
    if ( DLT(DLT_CRITICAL) )
    {
      Serial.print(T("esp01: No time of day from pool.ntp.org"));
    }
  }
  return;
}

/*----------------------------------------------------------------
 *
 * function: esp01_ntp
 *
 * brief:    Ask pool.ntp.org for the time of day
 *
 * return:   Unix time (and its milliseconds in ms), 0 if no answer
 *
 *----------------------------------------------------------------
 *
 * The esp01 AT firmware 1.2 has no AT+CIPSNTPCFG, so the target
 * asks the time server itself: a 48 byte NTP request over UDP on
 * link 4.  The answer's transmit time (bytes 40-47) is seconds
 * since 1900 and a binary fraction of a second.  A UDP answer can
 * be lost, so ask up to NTP_TRIES times.
 *
 *--------------------------------------------------------------*/
#define NTP_SIZE      48                // NTP request and answer
#define NTP_TX_TIME   40                // Transmit time in the answer
#define NTP_TO_UNIX   2208988800UL      // 1900 to 1970 in seconds
#define NTP_TRIES      3                // Requests before giving up
#define NTP_WAIT    1000                // ms for an answer

static unsigned long esp01_ntp
(
  unsigned int* ms                      // Milliseconds of the answer
)
{
  byte          tx_time[5];             // Bytes 40-44 of the answer
  byte          mode, stratum;          // Bytes 0 and 1 of the answer
  byte          ch;
  unsigned int  i, tries;
  unsigned long t;

  t = 0;
  *ms = 0;
  esp01_ntp_prefix_len = esp01_ntp_prefix_out = esp01_ntp_payload = 0;
  esp01_ntp_forward = esp01_ntp_client = esp01_ntp_overflow = esp01_ntp_dropping = false;
  esp01_ntp_active = true;
  AUX_SERIAL.print(T("AT+CIPSTART=4,\"UDP\",\"pool.ntp.org\",123\r\n"));
  if ( esp01_waitOK(0, esp01_MAX_WAITOK * 5) == false )   // Includes the DNS lookup
  {
    if ( DLT(DLT_INFO) )
    {
      Serial.print(T("esp01: Could not reach pool.ntp.org"));
    }
    AUX_SERIAL.print(T("AT+CIPCLOSE=4\r\n"));   // In case the link opened after all
    esp01_waitOK(0, esp01_MAX_WAITOK);
    esp01_ntp_finish();
    return 0;
  }

  for ( tries = 0; (tries != NTP_TRIES) && (t == 0); tries++ )
  {
    esp01_flush();                      // Drop a late answer to the last try
    AUX_SERIAL.print(T("AT+CIPSEND=4,48\r\n"));
    if ( esp01_wait_for(PSTR(">"), esp01_MAX_WAITOK) == false )
    {
      continue;
    }
    AUX_SERIAL.write((byte)0x1B);       // Version 3, client
    for ( i = 1; i != NTP_SIZE; i++ )
    {
      AUX_SERIAL.write((byte)0);
    }
    if ( esp01_wait_for(PSTR("+IPD,4,48:"), NTP_WAIT) == false )
    {
      continue;
    }

    mode = 0;
    stratum = 0;
    for ( i = 0; i != NTP_SIZE; i++ )   // The answer is binary
    {
      timer_new(&wdt_tick, 100);
      int input = -1;
      while ( wdt_tick && ((input = esp01_ntp_read()) < 0) )
      {
        continue;
      }
      if ( input < 0 )
      {
        break;                          // Cut short
      }
      ch = (byte)input;
      if ( i == 0 )
      {
        mode = ch & 7;
      }
      if ( i == 1 )
      {
        stratum = ch;
      }
      if ( (i >= NTP_TX_TIME) && (i < NTP_TX_TIME + 5) )
      {
        tx_time[i - NTP_TX_TIME] = ch;
      }
    }

    if ( (i == NTP_SIZE)
      && (mode == 4)                    // From a server
      && (stratum != 0) )               // and not a kiss of death
    {
      t = ((unsigned long)tx_time[0] << 24) | ((unsigned long)tx_time[1] << 16)
        | ((unsigned long)tx_time[2] << 8)  |  (unsigned long)tx_time[3];
      t -= NTP_TO_UNIX;
      *ms = (unsigned int)(((unsigned long)tx_time[4] * 1000UL) >> 8);
    }
  }

  AUX_SERIAL.print(T("AT+CIPCLOSE=4\r\n"));
  esp01_waitOK(0, esp01_MAX_WAITOK);
  esp01_ntp_finish();
  return t;
}

// A client frame starts here: if it does not fit, it is dropped from here
static void esp01_ntp_frame(void)
{
  esp01_deferred_frame = esp01_deferred_in;
  esp01_ntp_dropping = false;
}

static void esp01_ntp_defer(char ch)
{
  unsigned int next = (esp01_deferred_in + 1) % NTP_DEFER_SIZE;
  if ( esp01_ntp_dropping )
  {
    return;
  }
  if ( next == esp01_deferred_out )
  {
    // Never pass on a truncated command as though it were complete:
    // drop this frame, and keep the complete ones (CONNECT, CLOSED) before it
    esp01_deferred_in = esp01_deferred_frame;
    esp01_ntp_dropping = true;
    esp01_ntp_overflow = true;
    Serial.print(T("\r\nesp01: Client input overflow during NTP\r\n"));
    return;
  }
  esp01_deferred[esp01_deferred_in] = ch;
  esp01_deferred_in = next;
}

// Separate +IPD payloads by link and CONNECT/CLOSED lines before matching
// AT replies.  A client's payload may itself contain OK, ERROR or +IPD.
// Prefixes and payload counts survive split serial reads and NTP retries.
static int esp01_ntp_read(void)
{
  char ch;
  unsigned int link, length, i;
  bool possible, complete;

  while ( true )
  {
    if ( esp01_ntp_forward )
    {
      ch = esp01_ntp_prefix[esp01_ntp_prefix_out++];
      if ( esp01_ntp_prefix_out == esp01_ntp_prefix_len )
      {
        esp01_ntp_forward = false;
        esp01_ntp_prefix_len = esp01_ntp_prefix_out = 0;
      }
      return (byte)ch;
    }
    if ( aux_spool_available() == 0 )
    {
      return -1;
    }
    ch = aux_spool_read();
    if ( esp01_ntp_payload != 0 )
    {
      esp01_ntp_payload--;
      if ( esp01_ntp_client )
      {
        esp01_ntp_defer(ch);
        continue;
      }
      return (byte)ch;                   // Binary reply from the NTP link
    }
    if ( esp01_ntp_prefix_len == 0 )
    {
      if ( (ch != '+') && ((ch < '0') || (ch > '4')) )
      {
        return (byte)ch;
      }
    }
    esp01_ntp_prefix[esp01_ntp_prefix_len++] = ch;
    esp01_ntp_prefix[esp01_ntp_prefix_len] = 0;
    complete = false;
    possible = false;
    link = 4;
    length = 0;
    if ( esp01_ntp_prefix[0] == '+' )
    {
      if ( esp01_ntp_prefix_len <= 5 )
      {
        possible = strncmp_P(esp01_ntp_prefix, PSTR("+IPD,"), esp01_ntp_prefix_len) == 0;
      }
      else
      {
        possible = ((ch >= '0') && (ch <= '9')) || (ch == ',');
        complete = (ch == ':') && (sscanf_P(esp01_ntp_prefix, PSTR("+IPD,%u,%u:"), &link, &length) == 2);
      }
    }
    else
    {
      link = esp01_ntp_prefix[0] - '0';
      possible = (strncmp_P(esp01_ntp_prefix + 1, PSTR(",CONNECT\r\n"), esp01_ntp_prefix_len - 1) == 0)
              || (strncmp_P(esp01_ntp_prefix + 1, PSTR(",CLOSED\r\n"), esp01_ntp_prefix_len - 1) == 0);
      complete = possible && (ch == '\n');
    }
    if ( complete )
    {
      esp01_ntp_client = (link != 4);
      esp01_ntp_payload = length;
      if ( esp01_ntp_client )
      {
        esp01_ntp_frame();
        for ( i = 0; i != esp01_ntp_prefix_len; i++ )
        {
          esp01_ntp_defer(esp01_ntp_prefix[i]);
        }
        esp01_ntp_prefix_len = 0;
        continue;
      }
    }
    if ( complete || !possible || (esp01_ntp_prefix_len == sizeof(esp01_ntp_prefix) - 1) )
    {
      esp01_ntp_forward = true;          // An AT reply or the NTP packet's header
    }
  }
}

static void esp01_ntp_finish(void)
{
  // A client frame may have started just as the final OK arrived.
  // Keep any unclassified prefix ahead of the bytes still in AUX.
  esp01_ntp_frame();
  for ( unsigned int i = esp01_ntp_prefix_out; i < esp01_ntp_prefix_len; i++ )
  {
    esp01_ntp_defer(esp01_ntp_prefix[i]);
  }
  esp01_ntp_active = false;
}

/*----------------------------------------------------------------
 *
 * function: esp01_wait_for
 *
 * brief:    Wait for a fixed reply from the esp01
 *
 * return:   TRUE if it came within max_wait ms
 *
 *----------------------------------------------------------------
 *
 * Unlike esp01_waitOK() the time limit is not restarted by each
 * character, and the pattern is in flash (PSTR()).
 *
 *--------------------------------------------------------------*/
static bool esp01_wait_for
(
  const char*  pattern,                 // What to wait for, in flash
  unsigned int max_wait                 // How long to wait (ms)
)
{
  unsigned int i;
  char         ch;

  i = 0;
  timer_new(&wdt_tick, max_wait);
  while ( wdt_tick )
  {
    int input = esp01_ntp_read();
    if ( input >= 0 )
    {
      ch = (char)input;
      if ( ch == (char)pgm_read_byte(&pattern[i]) )
      {
        i++;
        if ( pgm_read_byte(&pattern[i]) == 0 )
        {
          return true;
        }
      }
      else
      {
        i = (ch == (char)pgm_read_byte(&pattern[0])) ? 1 : 0; // Start over, maybe with this character
      }
    }
  }
  return false;
}

/*----------------------------------------------------------------
 *
 * function: esp01_start_mDNS
 *
 * brief:    Answer to FET-<name>.local on the joined network
 *
 * return:   None, esp01_mDNS set TRUE if the esp01 took it
 *
 *----------------------------------------------------------------
 *
 * Older esp01 AT firmware has no AT+MDNS and says ERROR.  The
 * target is then only reachable by its IP address.
 *
 *--------------------------------------------------------------*/
static void esp01_start_mDNS(void)
{
  AUX_SERIAL.print(T("AT+MDNS=1,\"FET-")); AUX_SERIAL.print(namesensor[json_name_id]); AUX_SERIAL.print(T("\",\"_freetarget\",1090\r\n"));
  esp01_mDNS = esp01_waitOK(0,esp01_MAX_WAITOK);

  if ( DLT(DLT_CRITICAL) )
  {
    if ( esp01_mDNS )
    {
      Serial.print(T("esp01: Also reachable as FET-")); Serial.print(namesensor[json_name_id]); Serial.print(T(".local"));
    }
    else
    {
      Serial.print(T("esp01: Failed AT+MDNS, use the IP address"));
    }
  }

  return;
}

/*----------------------------------------------------------------
 *
 * function: esp01_hostname
 *
 * brief:    The name the target answers to on the joined network
 *
 * return:   TRUE and FET-<name>.local in s if mDNS is running
 *
 *--------------------------------------------------------------*/
bool esp01_hostname(char* s)
{
  *s = 0;
  if ( esp01_mDNS == false )
  {
    return false;
  }

  sprintf_P(s, PSTR("FET-%s.local"), namesensor[json_name_id]);
  return true;
}

/*----------------------------------------------------------------
 *
 * function: esp01_print_escaped
 *
 * brief:    Send an SSID or password inside an AT command
 *
 * return:   None
 *
 *----------------------------------------------------------------
 *
 * The AT command set needs a \ before any , " or \ in the text
 *
 *--------------------------------------------------------------*/
static void esp01_print_escaped(char* s)
{
  while ( *s != 0 )
  {
    if ( (*s == ',') || (*s == '"') || (*s == '\\') )
    {
      AUX_SERIAL.print('\\');
    }
    AUX_SERIAL.print(*s);
    s++;
  }

  return;
}


/*----------------------------------------------------------------
 *
 * function: void esp01_reset
 *
 * brief:    Take control of the ESP and issue a reset
 * 
 * return:   TRUE if the module acknowleges the command and restarts
 *
 *----------------------------------------------------------------
 *   
 * We don't know what state the ESP is in, so this function
 * isses +++AT to get contol of the device and reset it to 
 * factory defaults. 
 *   
 *--------------------------------------------------------------*/
static bool esp01_reset(void)
{
  unsigned int i;

  if ( json_token != TOKEN_WIFI )
  {
    return false;
  }

  if ( DLT(DLT_CRITICAL) )
  {
    Serial.print(T("esp01: Resetting esp01"));
  }
  
/*
 * Send out the break then restart the module
 */
  esp01_flush();
  AUX_SERIAL.print(T("+++"));
  delay(ONE_SECOND);
  AUX_SERIAL.print(T("AT+RST\r\n"));
  if ( (esp01_waitOK(0,esp01_MAX_WAITOK) == false) && DLT(DLT_CRITICAL) )
  {
    Serial.print(T("esp01: Failed to reset esp01"));
    return false;
  }

/*
 * Flush the stuff from the self test
 */
  delay(ONE_SECOND);
  esp01_flush();
  
/*
 * All done, 
 */
  for (i=0; i != esp01_N_CONNECT; i++)
  {
    esp01_connect[i] = false;
  }
  
  return true;
}


/*----------------------------------------------------------------
 *
 * function: bool esp01_is_present
 *
 * brief:    Determines if an esp01 is installed
 * 
 * return:   TRUE if the ESO-01 is installed
 *
 *----------------------------------------------------------------
 *   
 * The function outputs an AT<entere> to the auxilarry port and
 * waits to see if an OK is returned within one second.
 * 
 * This function can only be executed once after a reset.  After 
 * that time, the device may be in pass through mode and will not
 * do anything with the AT command
 *   
 *--------------------------------------------------------------*/

bool esp01_is_present(void)
{
  if ( esp01_known == false )             // The ESP is known not to exist
  {
    return 0;                             // Say it is not present
  }
  
/*
 * If the function has been exectued once, return the old results 
 */
  if ( esp01_first == false )
  {
    return esp01_present;
  }

/*
 * Determine if the esp01 is attached to the Accessory Connector
 */
  esp01_present = false;                  // Assume that the esp01 is not installed
  
  esp01_flush();                          // Eat any garbage that might be on the port

  AUX_SERIAL.print(T("+++"));
  delay(ONE_SECOND);
  AUX_SERIAL.print(T("AT\r\n"));            // Send out an AT command to the port
  esp01_present = esp01_waitOK(0,esp01_MAX_WAITOK);         // and wait for the OK to come back

/*
 * All done, return the esp01 present state
 */
  esp01_first = false;                   // Done it once.
  return esp01_present;
}


/*----------------------------------------------------------------
 *
 * function: bool esp01_test
 *
 * brief:    Tests to see if the WiFi responds to ATs
 * 
 * return:   Displayed on screen
 *
 *----------------------------------------------------------------
 *   
 * The function outputs an AT<entere> to the auxilarry port and
 * waits to see if an OK is returned within one second.
 * 
 * This function can only be executed once after a reset.  After 
 * that time, the device may be in pass through mode and will not
 * do anything with the AT command
 *   
 *--------------------------------------------------------------*/
void esp01_echo(void)
{
  char ch;                                  // Character read from esp01
  
  timer_new(&wdt_tick, esp01_MAX_WAITOK);
 
  while ( wdt_tick )
  {
    delay(1);
    if ( aux_spool_available() != 0 ) 
    {
      ch = aux_spool_read();
      Serial.print(ch);
      wdt_tick = esp01_MAX_WAITOK;
    }
  }

  return;
}

void esp01_test(void)
{
  timer_new(&wdt_tick, 0);                // Setup the timers in-case it is needed for diagnostics later
  
  esp01_flush();                          // Eat any garbage that might be on the port

  if ( esp01_is_present() == false )
  {
    Serial.print(T("\n\resp01 not present. Continuing test anyway")); 
  }

/*
 * Send out status commands
 */
 
  Serial.print(T("\n\rResetting esp01\n\r"));
  AUX_SERIAL.print(T("+++"));
  delay(ONE_SECOND * 1.1);
  AUX_SERIAL.print(T("AT+RST\r\n"));
  esp01_echo();
    
  Serial.print(T("\r\nSoftware Version\r\n"));
  AUX_SERIAL.print(T("AT+GMR\r\n"));         // Send out an AT command to the port
  esp01_echo();

  Serial.print(T("\r\nList of SSIDs\r\n"));
  AUX_SERIAL.print(T("AT+CWLAP\r\n"));       // Send out an AT command to the port
  esp01_echo();
    
/*
 * Initialize the WiFi if available
 */
   set_LED('*', '*', '.');                 // Hello World
   Serial.print(T("\r\nReinitializing esp01\r\n")); 
   esp01_init();                           // Prepare the WiFi channel if installed
   
/*
 * All done, return the esp01 present state
 */
  Serial.print(T("\r\nTest Over"));
  return;
}


/*----------------------------------------------------------------
 *
 * function: bool esp01_status
 *
 * brief:    Request and display stauts
 * 
 * return:   Displayed on screen
 *
 *----------------------------------------------------------------
 *   
 * The function issues a status command and sees what comes back
 * then it issues a PING on the four IP addressees that should
 * be attached to is.
 *--------------------------------------------------------------*/

static char* status_list[] = {"CWMODE_DEF",  "CWSAP_DEF", "CWJAP_DEF",
                              "CWDHCP_DEF",  "CIPAP_DEF", "CIPSTA_CUR",
                              "CWDHCPS_DEF", "CIPMODE",    "CIPSERVER",
                              "CIPMUX",      "CIPSTO", 0};        // Status List

void esp01_status(void)
{
  char ch;                                // Character read from esp01
  unsigned int i;
  char str[32];
  
/*
 * Get the status of the connection
 */
  Serial.print(T("\n\resp01_status\r\n"));

  AUX_SERIAL.print(T("+++"));
  delay(ONE_SECOND + ONE_SECOND/10);
  AUX_SERIAL.print(T("AT+CIPSTATUS\r\n"));

  timer_new(&wdt_tick, esp01_MAX_WAITOK);
  while ( wdt_tick  )
  {
    if ( aux_spool_available() != 0 ) 
    {
      ch = aux_spool_read();                  // Echo what comes back
      Serial.print(ch);
      wdt_tick = esp01_MAX_WAITOK;
    }
  }

/*
 * All of the settings
 */
  i=0;
  while (status_list[i] != 0)
  {
    Serial.print(T("\r\nStatus: ")); Serial.print(status_list[i]); Serial.print(T("\r\n"));
    AUX_SERIAL.print(T("AT+")); AUX_SERIAL.print(status_list[i]); AUX_SERIAL.print(T("?\r\n"));
    timer_new(&wdt_tick, esp01_MAX_WAITOK);
    
    while ( wdt_tick )
    {
      if ( aux_spool_available() != 0 ) 
      {
        ch = aux_spool_read();                  // Echo what comes back
        Serial.print(ch);
        wdt_tick = esp01_MAX_WAITOK;
      }
    }
    i++;
  }
  
/*
 * Ping and see what comes back
 */
  Serial.print(T("\n\resp01_ping\r\n"));

  for (i=0; i != esp01_N_CONNECT; i++)
  {
    AUX_SERIAL.print(T("+++"));
    delay(ONE_SECOND + ONE_SECOND/10);
    sprintf_P(str, PSTR("AT+PING=\"192.168.10.%d\"\r\n"), i);
    AUX_SERIAL.print(str);
    Serial.print(str);
    wdt_tick = esp01_MAX_WAITOK;
    while ( wdt_tick )
    {
      if ( aux_spool_available() != 0 ) 
      {
        ch = aux_spool_read();
        Serial.print(ch);
        wdt_tick = esp01_MAX_WAITOK;
      }
    }
  }
  
/*
 * All done, return the esp01 present state
 */
  Serial.print(T("\r\nDone\r\n"));
  return;
}


/*----------------------------------------------------------------
 *
 * function: bool esp01_myIP
 *
 * brief:    Obtain the current IP address
 * 
 * return:   Returned to a pointer
 *
 *----------------------------------------------------------------
 *   
 * The function issues a status command and sees what comes back
 * then it issues a PING on the four IP addressees that should
 * be attached to is.
 *--------------------------------------------------------------*/
#define myIP_IDLE   0
#define myIP_QUOTE1 1
#define myIP_QUOTE2 2

char ip[] = "AAA.BBB.CCC.DDD";

void esp01_myIP
  (
  char* return_value          // Place to return the results
  )
{
  char ch;
  unsigned int myIP_state;

  *return_value = 0;
  
  if ( esp01_station == false )                    // Joining may have failed
  {
    AUX_SERIAL.print(T("AT+CIPAP_CUR?\r\n"));        // Request the IP address
  }
  else
  {
    AUX_SERIAL.print(T("AT+CIPSTA_CUR?\r\n"));       // Request the IP address
  }

  myIP_state = myIP_IDLE;
  
  timer_new(&wdt_tick, esp01_MAX_WAITOK);
  
  while ( wdt_tick )
  {
    if ( aux_spool_available() != 0 ) 
    {
      ch = aux_spool_read();                      // Echo what comes back

      switch (myIP_state)
      {
        case myIP_IDLE: 
          if ( ch == '"' )
          {
            myIP_state = myIP_QUOTE1;
          }
          wdt_tick = esp01_MAX_WAITOK;
          break;
          
      case myIP_QUOTE1:                             // Accumulate the IP addres
          if ( ch == '"' )
          {
            return;
          }
          *return_value = ch;
          return_value++;
          *return_value = 0;
           wdt_tick = esp01_MAX_WAITOK;
          break;

     case myIP_QUOTE2: 
          break;
      }
    }
  }
  
/*
 * All done, return
 */
  return;
}

/*----------------------------------------------------------------
 *
 * function: void esp01_flush
 *
 * brief:    Flush any characters waiting in the buffer
 * 
 * return:   None
 *
 *----------------------------------------------------------------
 *   
 *   Just read the port and return when nothing is left 
 *   
 *--------------------------------------------------------------*/

 static void esp01_flush(void)
 {
   if ( esp01_ntp_active )
   {
     while ( esp01_ntp_read() >= 0 ) {}
     return;
   }
   while ( aux_spool_available() != 0 ) 
   {
    aux_spool_read();
   }

 /*
  * The buffer is empty, go home
  */
   return;
 }


/*----------------------------------------------------------------
 *
 * function: bool esp01_waitOK(0,esp01_MAX_WAITOK)
 *
 * brief:    Wait for the OK to come back
 * 
 * return:   FALSE if no OK came back
 *
 *----------------------------------------------------------------
 *   
 *   The function has a list of expected messsages and responses
 *   
 *   As each character is received, it is compared to the list and
 *   when it reaches the end of the list the value is returned
 *   
 *--------------------------------------------------------------*/

typedef struct
{
  unsigned int index;           // Where are we in the comparison
  char*        ptr;             // Pointer to the message
  bool         return_value;    // What to return if a match is made
} wait_message_t;

/*
 * Only the line that ends a command.  The esp01 also reports WIFI
 * CONNECTED, WIFI GOT IP, WIFI DISCONNECT and ready whenever they
 * happen; stopping on those left the command's own OK behind, where
 * it was taken as the answer to the next command.
 */
static wait_message_t wait_message[] = {
  { 0, "OK",               true },      // Command executed successfully (also SEND OK)
  { 0, "ERROR",           false },      // Command failed
  { 0, "FAIL",            false },      // Could not join the SSID (also SEND FAIL)
  { 0, 0, 0}
  };
  
static bool esp01_waitOK
  (
  unsigned int trace_on,                // Force the trace to be on for diagnostics
  unsigned int wait_time                // How long to wait before failing
  )
{
  char         ch;                      // Character from port
  unsigned int i;
  long         start;                   // Timer start
  
  i = 0;                                // Clear the indexes
  while (wait_message[i].ptr != 0 )
  {
    wait_message[i].index = 0;
    i++;
  }

  if ( DLT(DLT_DIAG) )
  {
    Serial.print(T("esp01_waitOK(x,")); Serial.print(wait_time); Serial.print(T(")"));
  }
  
/*
 * Loop for a second and see if OK comes back
 */
  timer_new(&wdt_tick, wait_time);
  
  while ( wdt_tick )
  {
    int input = -1;
    if ( esp01_ntp_active )
    {
      input = esp01_ntp_read();
    }
    else if ( aux_spool_available() != 0 )
    {
      input = (byte)aux_spool_read();
    }
    if ( input >= 0 )
    {
      wdt_tick = wait_time;
      ch = (char)input;
      if ( DLT(DLT_DIAG) )
      {
        Serial.print(ch);
      }

      i = 0;                                // Look through the list of messages
      while (wait_message[i].ptr != 0 )
      {
        if ( wait_message[i].ptr[wait_message[i].index] != ch ) // No match
        {
          wait_message[i].index = (wait_message[i].ptr[0] == ch) ? 1 : 0; // Start over, maybe with this character
        }
        else                                // Match
        {
          wait_message[i].index++;          // Look for the next entry
          if ( wait_message[i].ptr[wait_message[i].index] == 0 ) // Reached the end of the comparison
          {
            return wait_message[i].return_value;
          }
        }
        i++;
      }
    }
  }

/*
 * Time ran out without getting an OK.
 */
  return false;
}


/*----------------------------------------------------------------
 *
 * function: char esp01_read()
 *
 * brief:    Return a character from the Accessory port
 * 
 * return:   Next character waiting
 *
 *----------------------------------------------------------------
 *   
 *   The function checks to see if an esp01 is attached to the
 *   board.  
 *   
 *   Not attached - Perform regular WIFI_SERIAL.read()
 *   Attached     - Take a character from the IP queue
 *   
 *--------------------------------------------------------------*/

char esp01_read(void)
{
  char ch;                              // Working character
  
/*
 * Determine which source will be used to get the next character
 */
  if ( esp01_is_present() == false )
  {
    ch = aux_spool_read();
    return ch;                          // Just do a regular read from the aux port
  }

/*  
 *   We have an esp01 attached,  Get the character from the queue
 */
  if ( esp01_in_ptr == esp01_out_ptr )  // Is the queue empty?
  {
    ch = -1;                            // Return an error
  }
  else
  {
    ch = esp01_in_queue[esp01_out_ptr]; // Get the character out of the queueu
    esp01_out_ptr = (esp01_out_ptr + 1) % sizeof(esp01_in_queue);// increment and wrap around
  }

/*
 * All done, return the next character
 */
  return ch;
}

/*----------------------------------------------------------------
 *
 * function: unsigned int esp01_available_all)
 *
 * brief:    Determine ihow many characters are available
 * 
 * return:   Number of characters in the input queue
 *
 *----------------------------------------------------------------
 *   
 *   The function checks to see if an esp01 is attached to the
 *   board.  
 *   
 *   Not attached - Perform regular WIFI_SERIAL.gavailable_all)
 *   Attached     - Return the queue size
 *   
 *--------------------------------------------------------------*/

unsigned int esp01_available(void)
{
  unsigned int x;                       // Working character
  
/*
 * Determine which source will be used to get return the input size
 */
  if ( esp01_is_present() == false )
  {
    return aux_spool_available();           // Chars available if in != out
  }

/*  
 *   We have an esp01 attached,  Figure out the bytes in the queueu
 */
  if ( esp01_in_ptr < esp01_out_ptr )   // Have we wrapped around?
  {
    x = sizeof(esp01_in_queue) + esp01_in_ptr;  // add in the size offset
  }
  else
  {
    x = esp01_in_ptr;
  }

  x -= esp01_out_ptr;                   // Subtract the output pointer


/*
 * All done, return
 */
  return x;
}


/*----------------------------------------------------------------
 *
 * function: char esp01_send()
 *
 * brief:    Send a string over the IP port
 * 
 * return:   TRUE if the connection is active
 *
 *----------------------------------------------------------------
 *   
 *   The function checks to see if an esp01 is attached to the
 *   board.  
 *   
 *   Not attached - Do nothing
 *   Attached     - Output the control bytes to begin IP transmission
 *   
 *   The function operates on a bit of a kluge.  The esp01 has a 
 *   command AT+CIPSENDEX which will transmit the next N bytes 
 *   over the IP connection. The esp01 will also stop collecting 
 *   bytes and send the data if a NULL is received.
 *   
 *   The function uses a state machine
 *   
 *   Not ready to send out characters
 *   Filling the transmit buffer
 *   Kicking out the transmit buffer.
 *   
 *   This lets the application fill the tranmsit buffer as 
 *   quickly as possible until the buffer is full.
 *   
 *   The appplication must send a null to trigger the sending
 *   operation.
 *--------------------------------------------------------------*/
#define MAX_RETRY    2                  // Attempts to start a send.  Each one that fails costs
                                        // 3 s, and a shot is not finished until the score is sent

#define SEND_OFF    0                   // The send function is off
#define SEND_BUSY   1                   // The buffer is being sent.
#define SEND_WAIT   2                   // Wait for a long delay to expire
#define SEND_ERROR  3                   // Recover from an error

static unsigned int send_state[esp01_N_CONNECT]; // State of each connection

bool esp01_send_ch                      // Send a character
  (
    char ch,                            // Character to send
    int  connection                     // Which connection to send on
  )
{
  char str[2];

  str[0] = ch;
  str[1] = 0;
  return esp01_send(str, connection);
}

bool esp01_send
  (
    char* str,                          // String to send
    int  connection                     // Which connection to send on
  )
{
  unsigned int retry_count;             // Number of times to try again
  char AT_command[64];                  // Place to store a string
  char ch;                              // Character read back
  unsigned int len;                     // Length of string to send
  
/*
 * Determine if we actually have to do anything
 */
  if ( esp01_connect[connection] == false )  // No connection on this connection
  {
    return false;
  }

  len = 0;                                    // Figure out the size of the string
  while (*(str+len) )
  {
    len++;
  }
  if ( len > esp01_BUFFER_SIZE )
  {
    len = esp01_BUFFER_SIZE;
  }

  while ( aux_spool_available() != 0 )      // Eat any availble characters
  {
    ch = aux_spool_read();
    delay(2);
  }
  
/*  
 *   Loop here until the string has been output
 */
  retry_count = MAX_RETRY;
  while ( 1 )
  {
    switch ( send_state[connection] )
    {
      case SEND_OFF:                                      // The ESP is not ready to send, 
        sprintf_P(AT_command, PSTR("AT+CIPSEND=%d,%d\r\n"), connection, len); // Start and lie that we will send 2K of data
        AUX_SERIAL.print(AT_command);
        timer_new(&wdt_tick, esp01_MAX_WAITOK);           // Remember the starting time
        while ( wdt_tick ) // Wait for the > to come back within a second
        {
          if ( aux_spool_available() != 0 )               // Something available?
          {
            ch = aux_spool_read();
            if ( ch == '>' )                            // Is it the prompt?
            {
              set_LED(LED_WIFI_SEND);
              AUX_SERIAL.print(str);                   // Yes, ready to send
              send_state[connection] = SEND_BUSY;       // Wait for the buffer to be sent
              break;                                    // Break from timer while
            }
          }
        }
        if ( send_state[connection] == SEND_BUSY)
        {
          break;                                        // All good, break from SEND_OFF state
        }
        retry_count--;
        if ( retry_count == 0 )
        {
          send_state[connection] = SEND_ERROR;          // Fatal error, nothing more we can do
          Serial.print("send error");
        }
        else
        {
          send_state[connection] = SEND_WAIT;
          Serial.print("send wait");
        }
        break;

    case SEND_WAIT:
        AUX_SERIAL.print(T("+++"));                    // Command not acted on
        delay(ONE_SECOND + ONE_SECOND/10);
        send_state[connection] = SEND_OFF;
        break;

    case SEND_BUSY:                                       // Wait for the buffer to be sent
       if ( esp01_waitOK(0,esp01_MAX_WAITOK) )
       {
        send_state[connection] = SEND_OFF;                // Ready to next time
        set_LED(LED_READY);
        return true;
       }
       else
       {
        send_state[connection] = SEND_ERROR;
       }
       break;

    case SEND_ERROR:
        Serial.print(T("{\"SEND_ERROR\":")); Serial.print(connection); Serial.print(T(", \"SENDING\": \"")); Serial.print(str); Serial.print(T("\"}"));
        esp01_close(connection);                       // and discard this connection; the PC connects again
                                                       // (esp01_status() here added ~10 s; use TEST 19)
        send_state[connection] = SEND_OFF;             // Go back to the off state
        return false;                                  // And bail out                    
      }
  }

/*
 * All done, return
 */
  return true;
}

/*----------------------------------------------------------------
 *
 * function: char esp01_receive()
 *
 * brief:    Receive a string over the IP port
 * 
 * return:   Incoming characters saved to a queueu
 *
 *----------------------------------------------------------------
 *   
 *   The esp01 receives incoming characters on the IP connection, 
 *   parses the frame, and informs the application of what 
 *   connection received data, the length, and the contents
 *   
 *   ex
 *   
 *   +IPD,l,p:d         // IP-Data comes in from the target
 *                      // l - length
 *                      // p - port
 *                      // d - data
 *   0,CONNECT          // The target connects to the PC
 *   
 *   As with any IP type communications, there is a disconnect
 *   between what is sent and what is received.  In many cases 
 *   the sent data may be broken up over several received frames
 *   
 *   This function is a state machine that parses the incoming
 *   message and then buffers only the 'real' data so that it 
 *   can be extracted later on.
 *   
 *   While this ESP software keeps track of what connection is
 *   connected, esp01_receive() merges all of the connections into
 *   a single input stream.
 *   
 *--------------------------------------------------------------*/

#define WAIT_IDLE    0          // Wait for the + or connection,CONNECT to come along
#define WAIT_MESSAGE 1          // Wait for the a message to come along
#define WAIT_CONNECT 2          // The for the CONNECT message to appear
#define WAIT_CONNECTION 3       // Throw away the connection information
#define WAIT_SIZE    4          // Pull in the size buffer
#define WAIT_DATA    5          // Pull in the rest of the buffer

#define IS_UNKNOWN   0          // As yet the message is unknown
#define IS_CONNECT   1          // Message appears to be CONNECT
#define IS_CLOSED    2          // The message appears to be CLOSED
#define IS_IPD       4          // The message appears to be IPD

static char s_ipd[]     = "IPD,";       // IPD message
static char s_connect[] = "CONNECT\r\n";    // Connect message
static char s_closed[]  = "CLOSED\r\n";     // Disconnect message

void esp01_receive(void)
{
  char                ch;               // Working character
  static unsigned int state = WAIT_IDLE;// Receiver State
  static unsigned int count;            // Expected number of characters
  static unsigned int i;                // Itration counter
  static unsigned int connection;          // connection contained in CONNECT or CLOSED message
  static unsigned int message_type;     // Mesages is one of CONNECT, CLOSED, or IPD
  
/*
 * Determine if we actually have to do anything
 */
  if ( esp01_is_present() == false )
  {
    return;                             // Nope
  }

/*
 * Loop here while we have characters waiting for us
 */
  while ( (esp01_deferred_in != esp01_deferred_out) || (aux_spool_available() != 0) )
  {
    if ( (state == WAIT_DATA)          // Message data, but the queue is full?
        && (((esp01_in_ptr + 1) % sizeof(esp01_in_queue)) == esp01_out_ptr) )
    {
      break;                           // Leave the rest in the AUX spool until read_JSON()
    }                                  // has made room, rather than overwrite the queue
    if ( esp01_deferred_in != esp01_deferred_out )
    {
      ch = esp01_deferred[esp01_deferred_out];
      esp01_deferred_out = (esp01_deferred_out + 1) % NTP_DEFER_SIZE;
    }
    else
    {
      ch = aux_spool_read();
    }
    switch (state)                       // What do we do with it?
    {
      case WAIT_IDLE:                   // Stay here until we see a + or ,
        if ( (ch == '+') || (ch == ',' ) )// Synchronized and ready for the next state
        {
          i = 0;
          message_type = IS_CONNECT + IS_CLOSED + IS_IPD;  // Message could be anything
          state = WAIT_CONNECT;
        }
        
        if ( (ch >= '0') && (ch <= '9') )  // Connection identifier (ex 0,CONNECT)
        {
          connection = ch - '0';            // Checked against esp01_N_CONNECT before use
        }
        break;

      case WAIT_CONNECT:                // If the next character is NOT
        if ( (message_type & IS_CONNECT) && (ch != s_connect[i]) )
        {
          message_type &= ~IS_CONNECT;
        }
        if ( (message_type & IS_CLOSED) && (ch != s_closed[i]) )
        {
          message_type &= ~IS_CLOSED;
        }
        if ( (message_type & IS_IPD) && (ch != s_ipd[i]) )
        {
          message_type &= ~IS_IPD;
        }
          
        if ( message_type == IS_UNKNOWN ) // not from IPD
        {
          state = WAIT_IDLE;            // then, go back to the idle state
        }
        
        i++;                            // Yes, wait for the next character
        if ( (message_type & IS_CONNECT) && (s_connect[i] == 0) )        // Reached the end of CONNECT?
        { 
          Serial.print(T("{\"CONNECTION_START\": ")); Serial.print(connection); Serial.print(T("}"));
          if ( connection < esp01_N_CONNECT ) // The ESP-01 allows 5, we keep track of 3
          {
            esp01_connect[connection] = true;// Record the connection
            esp01_session_ms = millis();
          }
          POST_version();               // Send out the software version to keep the PC happy
          if ( connection < esp01_N_CONNECT )
          {
            esp01_resend_link = connection; // and later on the settings, and the shots it missed
            timer_new(&esp01_resend_tick, RESEND_WAIT);
          }
          else
          {
            show_echo();                // Send out the settings
          }
          state = WAIT_IDLE;            // and go back to waiting
        }
        if ( (message_type & IS_CLOSED) && (s_closed[i] == 0) )         // Reached the end of CLOSED?
        {                 
          Serial.print(T("{\"CONNECTION_CLOSE\":")); Serial.print(connection); Serial.print(T("}"));
          if ( connection < esp01_N_CONNECT )
          {
            esp01_connect[connection] = false;// No longer a valid connection
          }
          state = WAIT_IDLE;            // Go back to waiting       
        }
        if ( (message_type & IS_IPD) && (s_ipd[i] == 0) )               // Reached the end of IPD?
        {
          state = WAIT_CONNECTION;         // Go and pick up the connection number
        }
        break;
        
      case WAIT_CONNECTION:             // Throw away the connection since all input goes into one stream
        if ( ch == ',' )                // Don't do anything until you see a comma
        {
          state = WAIT_SIZE;
          count = 0;                    // Reset the count field
        }
        break;
        
      case WAIT_SIZE:                   // Scoop up the message size
        if ( ch == ':' )                // Stay here until you see a colin
        {
          state = (count != 0) ? WAIT_DATA : WAIT_IDLE; // Then jump to the next state (if there is data)
        }
        else
        {
          count = (count*10) + (ch -'0');  // Accumulate the count
        }
        break;

      case WAIT_DATA:
        esp01_in_queue[esp01_in_ptr] = ch;  // Save the data
        esp01_in_ptr = (esp01_in_ptr+1) % sizeof(esp01_in_queue);
        count--;                        // One less to read
        if ( count == 0 )               // No more?
        {
          state = WAIT_IDLE;            // Wait for the next message
        }
        break;
    }
    esp01_receiving = (state != WAIT_IDLE);
  }

 /*
  * That's it for this call
  */
  return;
}
/*----------------------------------------------------------------
 *
 * function: bool esp01_connected()
 *
 * brief:    Return the connection status
 * 
 * return:   TRUE if any connection is connected
 *
 *----------------------------------------------------------------
 *   
 *   Loops throught the available connections and ORs together the
 *   status of each connection
 *   
 *--------------------------------------------------------------*/
bool esp01_connected(void)
{ 
  unsigned int i;
  bool return_value;

  return_value = false;

  for (i=0; i != esp01_N_CONNECT; i++)
  {
    return_value |= esp01_connect[i];
  }
  
  return return_value;
}

/*----------------------------------------------------------------
 *
 * function: bool esp01_close()
 *
 * brief:    Close the open connections
 * 
 * return:   Nothing
 *
 *----------------------------------------------------------------
 *   
 *   Close the connection associated with this connection (connection)
 *   
 *   
 *--------------------------------------------------------------*/
void esp01_close
  (
  unsigned int connection                  // connection of connection to close
  )
{ 
  unsigned int i;
  char str[32];
  
/*
 * Send out the AT break if needed
 */
  if ( esp01_is_present() )
  {
    AUX_SERIAL.print(T("+++"));
    delay(ONE_SECOND);
      
    esp01_connect[connection] = false;                                 // and discard this connection
    sprintf_P(str, PSTR("AT+CIPCLOSE=%d\r\n"), connection);                    // Close this connection
    AUX_SERIAL.print(str);
    sprintf_P(str, PSTR("{\"CONNECTION_CLOSE\": %d}\r\n"), connection);   // Close this connection
    Serial.print(str);
          
/*
 * Wait and eat any junk that might be coming back
 */
    delay(ONE_SECOND);
    while ( aux_spool_available() )
    {
      aux_spool_read();
    }
  }
  
/*
 * All done, return
 */
  return;
}
