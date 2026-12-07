/*
 * Runs the Arduino esp01_init() against a simulated esp01 on a simulated
 * clock.
 *
 * With WIFI_SSID set, the target should join that network and answer to
 * FET-<name>.local, and if it can't, start its own network FET-<name> at
 * 192.168.10.9 so it can still be reached.  Either way the server on port
 * 1090 has to start.
 *
 * The simulated esp01 answers AT commands the way the real one does:
 * a command is only run when \r\n arrives, it answers "busy p..." while
 * it is still joining, it gives up joining after 15 seconds with FAIL,
 * and it reports WIFI CONNECTED / WIFI GOT IP / WIFI DISCONNECT at any
 * time.
 */
#include <deque>
#include <map>
#include <set>
#include <vector>
#include "arduino_stub.h"

std::string  serial_out;
SerialStub   Serial, Serial2, Serial3;
uint8_t      eeprom[EEPROM_SIZE + EEPROM_GUARD];
unsigned int eeprom_writes;
EEPROMStub   EEPROM;

#include "freETarget.h"
#include "json.h"
#include "token.h"
#include "gpio.h"
#include "diag_tools.h"
#include "compute_hit.h"
#include "analog_io.h"
#if __has_include("wall_clock.h")               // Sketches with the time of day
#include "wall_clock.h"
#endif

/*
 * The display port gets its own capture, so serial_out is just USB
 */
struct DisplayStub
{
  std::string out;
  void print(const char* s) { out += s; }
};
static DisplayStub display_port;
#undef  DISPLAY_SERIAL
#define DISPLAY_SERIAL display_port

/*
 * Simulated time: one tick each time the sketch finds nothing to read
 */
static unsigned long now_ms;
static std::set<volatile unsigned long*> timers;

unsigned int timer_new(volatile unsigned long* t, unsigned long start)
{
  *t = start;
  timers.insert(t);
  return 1;
}

#undef  millis
#define millis() (now_ms)

static void tick(void)
{
  now_ms++;
  for ( volatile unsigned long* t : timers )
  {
    if ( *t != 0 )
    {
      (*t)--;
    }
  }
}

/*
 * The esp01
 */
#define LINK_GOOD      0                        // > then SEND OK
#define LINK_NO_PROMPT 1                        // busy s... and no >: still sending the last one
#define LINK_NO_ACK    2                        // > but the PC never acknowledges

#define NTP_GOOD       0                        // pool.ntp.org answers
#define NTP_NO_NET     1                        // No internet: DNS Fail
#define NTP_LOST_ONCE  2                        // The first answer is lost
#define NTP_SILENT     3                        // Never answers
#define NTP_KOD        4                        // Answers with stratum 0 (kiss of death)

static double true_rate = 1.0;                  // Real ms per simulated ms: the board's oscillator is off
#define TRUE_TIME_MS(ms) (1796587000000ULL + (unsigned long long)((ms) * true_rate)) // The time of day at simulated ms

struct Network
{
  std::string ssid;
  std::string pwd;
  bool        answers = true;                   // false: the join never comes back
  bool        noisy   = false;                  // Reports WIFI ... lines during setup
  bool        mdns    = true;                   // false: AT firmware without AT+MDNS
  int         link    = LINK_GOOD;              // How AT+CIPSEND goes
  int         ntp     = NTP_GOOD;               // How pool.ntp.org answers
};

struct FakeEsp
{
  Network                  network;
  std::string              line;                // Command being received
  std::vector<std::string> commands;            // Every command received
  std::deque<char>         ready;               // Sent back, waiting to be read
  std::vector<std::pair<unsigned long, std::string>> later;
  unsigned long            busy_until;
  int                      mode;                // 1 station, 2 access point
  int                      mux;
  bool                     joined;
  bool                     server;
  int                      busy_count;
  int                      sleep = 1;           // 1: modem sleep, the esp01's default as a station
  int                      data_left;           // Bytes still to come after >
  std::string              sent;                // What reached the PC
  std::map<int, std::string> sent_to;           // The same, by connection
  int                      data_conn;           // Connection the bytes after > are for
  std::vector<int>         closed;              // Connections closed with AT+CIPCLOSE
  bool                     udp_open;            // Link 4 to pool.ntp.org
  bool                     udp_closed;          // and closed again
  int                      ntp_requests;        // NTP requests sent
  std::string              ntp_request;         // The one being received
  std::string              joined_ssid, joined_pwd, ap_ssid, mdns_host;

  void reset(const Network& n)
  {
    *this = FakeEsp();
    network = n;
    mode = 2;
  }

  void send(unsigned long delay_ms, const std::string& text) { later.push_back(std::make_pair(now_ms + delay_ms, text)); }

  void deliver(void)
  {
    for ( size_t i = 0; i != later.size(); )
    {
      if ( later[i].first <= now_ms )
      {
        ready.insert(ready.end(), later[i].second.begin(), later[i].second.end());
        later.erase(later.begin() + i);
      }
      else
      {
        i++;
      }
    }
  }

  void print(const char* s) { while ( *s ) put(*s++); }
  void print(char* s)       { print((const char*)s); }
  void print(char c)        { put(c); }
  void write(uint8_t c)     { put((char)c); }
  template <typename T> void print(T value) { print(std::to_string(value).c_str()); }

  void put(char c)
  {
    if ( data_left > 0 && data_conn == 4 )      // An NTP request
    {
      ntp_request += c;
      if ( --data_left == 0 )
      {
        send(5, "\r\nRecv 48 bytes\r\n\r\nSEND OK\r\n");
        ntp_answer();
      }
      return;
    }
    if ( data_left > 0 )                        // After >, the bytes of an AT+CIPSEND
    {
      sent += c;
      sent_to[data_conn] += c;
      if ( --data_left == 0 && network.link == LINK_GOOD )
      {
        send(5, "\r\nRecv bytes\r\n\r\nSEND OK\r\n");
      }
      return;
    }
    line += c;
    if ( line.size() >= 2 && line.compare(line.size() - 2, 2, "\r\n") == 0 )
    {
      std::string cmd = line.substr(0, line.size() - 2);
      line.clear();
      while ( cmd.compare(0, 3, "+++") == 0 )   // Escape from pass through mode
      {
        cmd.erase(0, 3);
      }
      handle(cmd);
    }
  }

  /*
   * "abc\,d","pwd" -> abc,d and pwd.  false if not two quoted strings.
   */
  static bool parse_two(const std::string& s, std::string& a, std::string& b)
  {
    std::string* out[2] = {&a, &b};
    size_t i = 0;
    for ( int n = 0; n != 2; n++ )
    {
      if ( n == 1 && (i >= s.size() || s[i++] != ',') ) return false;
      if ( i >= s.size() || s[i++] != '"' ) return false;
      for ( ;; )
      {
        if ( i >= s.size() ) return false;
        char c = s[i++];
        if ( c == '"' ) break;
        if ( c == '\\' )
        {
          if ( i >= s.size() ) return false;
          c = s[i++];
        }
        else if ( c == ',' )
        {
          return false;                         // Unescaped comma splits the argument
        }
        *out[n] += c;
      }
    }
    return i == s.size();
  }

  /*
   * The time server's answer, 30 ms after the request
   */
  void ntp_answer(void)
  {
    ntp_requests++;
    bool valid = ntp_request.size() == 48 && (uint8_t)ntp_request[0] == 0x1B
              && ntp_request.find_first_not_of('\0', 1) == std::string::npos;
    ntp_request.clear();
    if ( !valid || network.ntp == NTP_SILENT || (network.ntp == NTP_LOST_ONCE && ntp_requests == 1) )
    {
      return;
    }
    unsigned long long t = TRUE_TIME_MS(now_ms + 30);
    unsigned long long ntp_seconds = t / 1000 + 2208988800ULL;
    unsigned long long fraction = ((t % 1000) << 32) / 1000;
    std::string packet(48, '\0');
    packet[0] = 0x24;                           // Version 4, server
    packet[1] = network.ntp == NTP_KOD ? 0 : 2; // Stratum
    for ( int i = 0; i != 4; i++ )
    {
      packet[40 + i] = (char)(ntp_seconds >> (24 - 8 * i));
      packet[44 + i] = (char)(fraction >> (24 - 8 * i));
    }
    send(30, "\r\n+IPD,4,48:" + packet);
  }

  void handle(const std::string& cmd)
  {
    commands.push_back(cmd);
    if ( now_ms < busy_until )
    {
      busy_count++;
      send(1, "busy p...\r\n");
      return;
    }

    if ( cmd == "AT+RST" )
    {
      send(1, "\r\nOK\r\n");
      send(300, "\x80\x1b garbage at 74880 baud \r\nready\r\n");
      if ( network.noisy )                      // Rejoins the network it was on
      {
        send(2000, "WIFI CONNECTED\r\n");
        send(2500, "WIFI GOT IP\r\n");
        send(2600, "WIFI DISCONNECT\r\n");
        send(3000, "WIFI CONNECTED\r\n");
        send(3500, "WIFI GOT IP\r\n");
      }
      return;
    }
    if ( cmd == "AT" || cmd == "ATE0" || cmd == "AT+RFPOWER=80" || cmd == "AT+CIPSTO=7000"
      || cmd == "AT+CWDHCP_DEF=0,1" || cmd == "AT+CIPAP_DEF=\"192.168.10.9\",\"192.168.10.9\"" )
    {
      send(1, "\r\nOK\r\n");
      return;
    }
    if ( cmd == "AT+CWQAP" )
    {
      send(1, "\r\nOK\r\n");
      if ( joined ) send(5, "WIFI DISCONNECT\r\n");
      joined = false;
      return;
    }
    if ( cmd == "AT+CWMODE_DEF=1" || cmd == "AT+CWMODE_DEF=2" )
    {
      mode = cmd.back() - '0';
      if ( mode == 2 && joined ) send(5, "WIFI DISCONNECT\r\n");
      joined = joined && mode == 1;
      send(1, "\r\nOK\r\n");
      return;
    }
    if ( cmd.compare(0, 13, "AT+CWSAP_DEF=") == 0 )
    {
      ap_ssid = cmd.substr(14, cmd.find('"', 14) - 14);
      send(1, "\r\nOK\r\n");
      return;
    }
    if ( cmd == "AT+CIPMUX=1" )
    {
      mux = 1;
      send(1, "\r\nOK\r\n");
      return;
    }
    if ( cmd == "AT+CIPSERVER=1,1090" )
    {
      server = (mux == 1);
      send(1, server ? "\r\nOK\r\n" : "\r\nERROR\r\n");
      return;
    }
    if ( cmd.compare(0, 13, "AT+CWJAP_DEF=") == 0 )
    {
      std::string ssid, pwd;
      if ( mode != 1 || !parse_two(cmd.substr(13), ssid, pwd) )
      {
        send(1, "\r\nERROR\r\n");
        return;
      }
      if ( !network.answers )
      {
        return;                                 // The answer is lost
      }
      if ( ssid == network.ssid && pwd == network.pwd )
      {
        joined = true;
        joined_ssid = ssid;
        joined_pwd = pwd;
        busy_until = now_ms + 4000;
        send(3000, "WIFI CONNECTED\r\n");
        send(4000, "WIFI GOT IP\r\n\r\nOK\r\n");
      }
      else
      {
        busy_until = now_ms + 15000;
        send(15000, "+CWJAP:1\r\n\r\nFAIL\r\n");
      }
      return;
    }
    if ( cmd == "AT+SLEEP=0" )
    {
      sleep = 0;
      send(1, "\r\nOK\r\n");
      return;
    }
    if ( cmd.compare(0, 8, "AT+MDNS=") == 0 )
    {
      std::string host = cmd.substr(11, cmd.find('"', 11) - 11);
      bool ok = network.mdns && mode == 1 && joined                     // Station only
             && cmd == "AT+MDNS=1,\"" + host + "\",\"_freetarget\",1090";
      if ( ok ) mdns_host = host;
      send(1, ok ? "\r\nOK\r\n" : "\r\nERROR\r\n");
      return;
    }
    if ( cmd.compare(0, 11, "AT+CIPSEND=") == 0 )
    {
      int connection, len;
      if ( sscanf(cmd.c_str() + 11, "%d,%d", &connection, &len) != 2 || len <= 0 )
      {
        send(1, "\r\nERROR\r\n");
        return;
      }
      if ( network.link == LINK_NO_PROMPT )
      {
        send(1, "busy s...\r\n");
        return;
      }
      if ( connection == 4 && !udp_open )
      {
        send(1, "link is not valid\r\n\r\nERROR\r\n");
        return;
      }
      send(1, "\r\nOK\r\n> ");
      data_left = len;                          // The next len bytes are data, acknowledged or not
      data_conn = connection;
      return;
    }
    if ( cmd == "AT+CIPSTART=4,\"UDP\",\"pool.ntp.org\",123" )
    {
      if ( mux != 1 || mode != 1 || !joined || udp_open )
      {
        send(1, "\r\nERROR\r\n");
      }
      else if ( network.ntp == NTP_NO_NET )
      {
        send(3000, "DNS Fail\r\n\r\nERROR\r\n");
      }
      else
      {
        udp_open = true;
        send(50, "4,CONNECT\r\n\r\nOK\r\n");
      }
      return;
    }
    if ( cmd == "AT+CIPCLOSE=4" )
    {
      send(1, udp_open ? "4,CLOSED\r\n\r\nOK\r\n" : "\r\nERROR\r\n");
      udp_closed = udp_open;
      udp_open = false;
      return;
    }
    if ( cmd.compare(0, 12, "AT+CIPCLOSE=") == 0 )
    {
      closed.push_back(atoi(cmd.c_str() + 12));
      send(1, "\r\nOK\r\n");
      return;
    }
    if ( cmd == "AT+CIPSTA_CUR?" )
    {
      send(1, std::string("+CIPSTA_CUR:ip:\"") + (joined ? "192.168.1.57" : "0.0.0.0")
              + "\"\r\n+CIPSTA_CUR:gateway:\"192.168.1.1\"\r\n\r\nOK\r\n");
      return;
    }
    if ( cmd == "AT+CIPAP_CUR?" )
    {
      send(1, mode == 2 ? "+CIPAP_CUR:ip:\"192.168.10.9\"\r\n\r\nOK\r\n" : "\r\nERROR\r\n");
      return;
    }
    send(1, "\r\nERROR\r\n");                   // Not a command, e.g. two run together
  }
};

static FakeEsp esp;

#undef  AUX_SERIAL
#define AUX_SERIAL esp

int aux_spool_available(void)
{
  esp.deliver();
  if ( esp.ready.empty() )
  {
    tick();
    esp.deliver();
  }
  return (int)esp.ready.size();
}

char aux_spool_read(void)
{
  if ( esp.ready.empty() )
  {
    return 0;
  }
  char ch = esp.ready.front();
  esp.ready.pop_front();
  return ch;
}

/*
 * What the sketch needs from elsewhere
 */
const char* namesensor[] = {"TARGET", "1", "2", "WODEN"};
int  json_name_id;
int  json_token;
int  json_wifi_channel;
char json_wifi_ssid[esp01_SSID_SIZE_32];
char json_wifi_pwd[esp01_PWD_SIZE];
bool do_dlt(unsigned int level) { return level == DLT_CRITICAL; }

static volatile unsigned long wdt_tick;
static bool esp01_present;
static bool esp01_known;
static bool esp01_first;
static bool esp01_station;
static bool esp01_mDNS;
static bool esp01_connect[esp01_N_CONNECT];
static unsigned int send_state[esp01_N_CONNECT];
void set_LED(int, int, int) {}
void esp01_status(void) {}                      // Diagnostics; older sketches call it from esp01_send()
#define myIP_IDLE   0
#define myIP_QUOTE1 1
#define myIP_QUOTE2 2

static bool esp01_waitOK(unsigned int trace_on, unsigned int wait_time);
static bool esp01_reset(void);
static void sim_delay(unsigned long ms)
{
  while ( ms-- != 0 )
  {
    tick();
  }
}
#define delay(ms) sim_delay(ms)

static void esp01_flush(void);
static bool esp01_join(void);
static void esp01_start_AP(void);
static void esp01_print_escaped(char* s);
static void esp01_start_mDNS(void);
void esp01_close(unsigned int connection);
static bool esp01_wait_for(const char* pattern, unsigned int max_wait);
static unsigned long esp01_ntp(unsigned int* ms);
static void esp01_set_time(unsigned int dlt);
static int esp01_ntp_read(void);
static void esp01_ntp_defer(char ch);
static void esp01_ntp_finish(void);
static volatile unsigned long esp01_ntp_tick;
static unsigned int esp01_ntp_failures;
void POST_version(void) { char version[] = "freETarget test\r\n"; output_to_all(version); }
static unsigned int echoes;
void show_echo(void) { echoes++; }              // The settings
static void send_utc(shot_record_t* shot);
long json_long;
shot_record_t record[SHOT_STRING];              // The last shots, for a PC that missed them
volatile unsigned int this_shot, last_shot;
unsigned int shot_number;
static volatile unsigned long esp01_resend_tick;
static int esp01_resend_link = -1;

#include "esp01_clock_host.inc"                 // wall_clock.ino, empty for older sketches
#include "esp01_host.inc"

/*
 * What send_score() and send_miss() need from elsewhere
 */
int      json_sensor_angle;
int      json_target_type;
int      json_send_miss = 1;
int      my_ring = TOKEN_UNDEF, whos_ring = TOKEN_UNDEF;
volatile unsigned long gpt;
sensor_t sensor[4];
int      token_take(void) { return 0; }
void     token_poll(void) {}
int      token_give(void) { return 0; }
int      token_available(void) { return 0; }
void     remap_target(double* x, double* y) { (void)x; (void)y; }
double   temperature_C(void) { return 21.5; }
int      analogRead(int) { return 250; }

#include "esp01_gpio_host.inc"
#ifndef WIFI_BATCH_SIZE                         // Sketches before WiFi batching
#define WIFI_BATCH_SIZE 2
void output_begin(void) {}
void output_end(void) {}
#endif
#include "esp01_score_host.inc"

static int count_sends(void)
{
  int n = 0;
  for ( const std::string& c : esp.commands )
  {
    n += c.compare(0, 11, "AT+CIPSEND=") == 0;
  }
  return n;
}

/*
 * Run esp01_init() and ask for the IP address
 */
struct Result
{
  unsigned long seconds;                        // How long esp01_init() took
  std::string   ip;
  std::string   hostname;                       // What ECHO shows as WiFi_HOSTNAME
};

static Result start(const char* ssid, const char* pwd, const Network& network)
{
  Result r;
  char   ip[32];

  esp.reset(network);
  serial_out.clear();
  json_token = TOKEN_WIFI;
  json_name_id = 3;
  json_wifi_channel = 6;
  strcpy(json_wifi_ssid, ssid);
  strcpy(json_wifi_pwd, pwd);
#ifdef CLOCK_NTP
  wall_clock_src = CLOCK_NONE;                  // Power up
#endif

  unsigned long began = now_ms;
  esp01_init();
  r.seconds = (now_ms - began + 500) / 1000;
  esp01_myIP(ip);
  r.ip = ip;
  if ( esp01_hostname(ip) ) r.hostname = ip;
  return r;
}

static int failures;
#define CHECK(cond, ...) do { if ( !(cond) ) { failures++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while ( 0 )

#ifdef CLOCK_NTP
/*
 * The clock should be within a second of the time of day, and the
 * link to the time server closed before the server was started
 */
static void expect_ntp(const char* name, int requests)
{
  long long error_ms = (long long)wall_clock_at(now_ms) * 1000 - (long long)TRUE_TIME_MS(now_ms);
  CHECK(wall_clock_source() == CLOCK_NTP, "%s: clock not set by NTP\n%s", name, serial_out.c_str());
  CHECK(error_ms > -1000 && error_ms <= 0, "%s: clock %lld ms off", name, error_ms);
  CHECK(esp.ntp_requests == requests, "%s: %d NTP requests, not %d", name, esp.ntp_requests, requests);
  CHECK(esp.udp_closed && !esp.udp_open, "%s: UDP link left open", name);
  size_t start_at = 0, server_at = 0;
  for ( size_t i = 0; i != esp.commands.size(); i++ )
  {
    if ( esp.commands[i].compare(0, 11, "AT+CIPSTART") == 0 ) start_at = i;
    if ( esp.commands[i] == "AT+CIPSERVER=1,1090" ) server_at = i;
  }
  CHECK(start_at != 0 && start_at < server_at, "%s: time server asked after the server started", name);
  CHECK(serial_out.find("Time of day from pool.ntp.org") != std::string::npos, "%s: not logged\n%s", name, serial_out.c_str());
}

static void expect_no_ntp(const char* name)
{
  CHECK(wall_clock_source() == CLOCK_NONE, "%s: clock set by %s", name, wall_clock_source_name(wall_clock_source()));
  CHECK(!esp.udp_open, "%s: UDP link left open", name);
}
#endif

static void expect_server(const char* name)
{
  CHECK(esp.server, "%s: server on port 1090 not started", name);
  CHECK(esp.busy_count == 0, "%s: %d commands sent while the esp01 was busy", name, esp.busy_count);
  CHECK(serial_out.find("Failed AT+CIP") == std::string::npos, "%s: %s", name, serial_out.c_str());
}

int main(void)
{
  Network range;
  range.ssid = "RangeNet";
  range.pwd  = "secret99";
  Result r;
  unsigned long base;                           // Start-up time without joining

  /*
   * No WIFI_SSID: be FET-WODEN at 192.168.10.9
   */
  r = start("", "", range);
  CHECK(esp.mode == 2 && esp.ap_ssid == "FET-WODEN", "No SSID: mode %d, AP \"%s\"", esp.mode, esp.ap_ssid.c_str());
  CHECK(r.ip == "192.168.10.9", "No SSID: IP \"%s\"", r.ip.c_str());
  CHECK(r.hostname.empty() && esp.mdns_host.empty(), "No SSID: mDNS \"%s\"", r.hostname.c_str());
  expect_server("No SSID");
#ifdef CLOCK_NTP
  expect_no_ntp("No SSID");
  CHECK(esp.ntp_requests == 0, "No SSID: asked the time server as an access point");
#endif
  base = r.seconds;

  /*
   * Right password: joined, router's address, no access point
   */
  r = start("RangeNet", "secret99", range);
  CHECK(esp.joined && esp.mode == 1, "Joining: not joined (mode %d)\n%s", esp.mode, serial_out.c_str());
  CHECK(esp.ap_ssid.empty(), "Joining: also started AP \"%s\"", esp.ap_ssid.c_str());
  CHECK(r.ip == "192.168.1.57", "Joining: IP \"%s\"", r.ip.c_str());
  CHECK(r.seconds <= base + 5, "Joining: took %lu s more than without", r.seconds - base);
  CHECK(serial_out.find("secret99") == std::string::npos, "Joining: password written to the log");
  CHECK(esp.mdns_host == "FET-WODEN" && r.hostname == "FET-WODEN.local", "Joining: mDNS \"%s\", hostname \"%s\"",
        esp.mdns_host.c_str(), r.hostname.c_str());
  CHECK(serial_out.find("reachable as FET-WODEN.local") != std::string::npos, "Joining: name not logged\n%s", serial_out.c_str());
  CHECK(esp.sleep == 0, "Joining: modem sleep left on");
  expect_server("Joining");
#ifdef CLOCK_NTP
  expect_ntp("Joining", 1);

  /*
   * pool.ntp.org on a network without internet, losing an answer, never
   * answering, or saying go away: joined and serving either way
   */
  {
    static const char* name[] = {"", "No internet", "NTP answer lost", "NTP silent", "NTP kiss of death"};
    for ( int ntp = NTP_NO_NET; ntp <= NTP_KOD; ntp++ )
    {
      Network n = range;
      n.ntp = ntp;
      r = start("RangeNet", "secret99", n);
      CHECK(esp.joined && r.ip == "192.168.1.57", "%s: not joined, IP \"%s\"", name[ntp], r.ip.c_str());
      CHECK(r.seconds <= base + 9, "%s: took %lu s more than without", name[ntp], r.seconds - base);
      expect_server(name[ntp]);
      if ( ntp == NTP_LOST_ONCE )
      {
        expect_ntp(name[ntp], 2);
      }
      else
      {
        expect_no_ntp(name[ntp]);
        CHECK(serial_out.find("No time of day") != std::string::npos, "%s: not logged\n%s", name[ntp], serial_out.c_str());
      }
      printf("  %s: %d NTP requests, start-up %lu s\n", name[ntp], esp.ntp_requests, r.seconds);
    }
  }
#endif

  /*
   * The esp01 announces WIFI CONNECTED / GOT IP / DISCONNECT during setup
   */
  Network noisy = range;
  noisy.noisy = true;
  r = start("RangeNet", "secret99", noisy);
  CHECK(esp.joined && r.ip == "192.168.1.57", "Noisy: not joined, IP \"%s\"\n%s", r.ip.c_str(), serial_out.c_str());
  CHECK(serial_out.find("Failed") == std::string::npos, "Noisy: %s", serial_out.c_str());
  expect_server("Noisy");

  /*
   * , " and \ in the SSID and password
   */
  Network odd;
  odd.ssid = "Range,\"Net\"\\2";
  odd.pwd  = "p,w\"d\\";
  r = start(odd.ssid.c_str(), odd.pwd.c_str(), odd);
  CHECK(esp.joined && esp.joined_ssid == odd.ssid && esp.joined_pwd == odd.pwd,
        "Escaping: joined %d as \"%s\"", esp.joined, esp.joined_ssid.c_str());
  expect_server("Escaping");

  /*
   * AT firmware without AT+MDNS: joined and serving, reachable by IP only
   */
  Network old_at = range;
  old_at.mdns = false;
  r = start("RangeNet", "secret99", old_at);
  CHECK(esp.joined && r.ip == "192.168.1.57", "No AT+MDNS: not joined, IP \"%s\"", r.ip.c_str());
  CHECK(r.hostname.empty(), "No AT+MDNS: hostname \"%s\"", r.hostname.c_str());
  CHECK(serial_out.find("Failed AT+MDNS") != std::string::npos, "No AT+MDNS: not logged\n%s", serial_out.c_str());
  expect_server("No AT+MDNS");

  /*
   * Wrong password: the esp01 says FAIL after 15 s, fall back to FET-WODEN
   */
  r = start("RangeNet", "wrong", range);
  CHECK(!esp.joined && esp.mode == 2 && esp.ap_ssid == "FET-WODEN", "Wrong password: mode %d, AP \"%s\"", esp.mode, esp.ap_ssid.c_str());
  CHECK(r.ip == "192.168.10.9", "Wrong password: IP \"%s\"", r.ip.c_str());
  CHECK(r.hostname.empty() && esp.mdns_host.empty(), "Wrong password: mDNS \"%s\"", r.hostname.c_str());
  CHECK(r.seconds >= base + 15 && r.seconds <= base + 17, "Wrong password: took %lu s more than without, not about 15", r.seconds - base);
  CHECK(serial_out.find("Could not join RangeNet") != std::string::npos, "Wrong password: not logged\n%s", serial_out.c_str());
  expect_server("Wrong password");

  /*
   * The esp01 never answers the join: fall back after 20 s
   */
  Network silent = range;
  silent.answers = false;
  r = start("RangeNet", "secret99", silent);
  CHECK(esp.mode == 2 && esp.ap_ssid == "FET-WODEN", "No answer: mode %d, AP \"%s\"", esp.mode, esp.ap_ssid.c_str());
  CHECK(r.seconds >= base + 20 && r.seconds <= base + 22, "No answer: took %lu s more than without, not about 20", r.seconds - base);

  /*
   * Sending a score piece to a connected PC
   */
  char piece[] = "\"shot\":1, \"x\":1.23, \"y\":-4.56";
  for ( int link = LINK_GOOD; link <= LINK_NO_ACK; link++ )
  {
    static const char* name[] = {"Good link", "No > prompt", "No SEND OK"};
    Network n = range;
    n.link = link;
    start("RangeNet", "secret99", n);
    esp01_connect[0] = true;
    send_state[0] = SEND_OFF;
    serial_out.clear();
    unsigned long began = now_ms;
    bool sent = esp01_send(piece, 0);
    unsigned long ms = now_ms - began;
    if ( link == LINK_GOOD )
    {
      CHECK(sent && esp.sent == piece && esp01_connect[0], "%s: sent %d \"%s\"", name[link], sent, esp.sent.c_str());
      CHECK(ms < 100, "%s: took %lu ms", name[link], ms);
    }
    else
    {
      CHECK(!sent && !esp01_connect[0] && esp.closed.size() == 1 && esp.closed[0] == 0,
            "%s: sent %d, still connected %d, %zu closed", name[link], sent, esp01_connect[0], esp.closed.size());
      CHECK(ms <= 8000, "%s: gave up after %.1f s, more than 8 s", name[link], ms / 1000.0);
      CHECK(serial_out.find("SEND_ERROR") != std::string::npos, "%s: not reported", name[link]);
    }
    CHECK(send_state[0] == SEND_OFF, "%s: left in state %u", name[link], send_state[0]);
  }

  /*
   * A score, a miss and a long message to PCs on connections 0 and 2.
   * Each PC gets exactly what went out over USB, in one AT+CIPSEND per
   * PC for a score or a miss.
   */
  {
    shot_record_t shot;
    memset(&shot, 0, sizeof(shot));
    shot.shot_number = 7;
    shot.xphys_mm = 3.5;
    shot.yphys_mm = -1.25;
    shot.timer_count[N] = 168; shot.timer_count[E] = 0; shot.timer_count[S] = 73; shot.timer_count[W] = 158;
    shot.shot_time = 1250260800UL;                // TEST 29 puts micros() here: "time":1250260.80 after 1000 s up
#ifdef CLOCK_NTP
    shot.shot_ms = 1500;                          // Before the clock was set
#endif

    const char* what[] = {"Score", "Miss", "Long message"};
    for ( int m = 0; m != 3; m++ )
    {
      start("RangeNet", "secret99", range);
      esp01_connect[0] = esp01_connect[2] = true;
      esp.commands.clear();
      serial_out.clear();
      display_port.out.clear();
      if ( m == 0 ) send_score(&shot);
      if ( m == 1 ) send_miss(&shot);
      if ( m == 2 )
      {
        output_begin();
        for ( int line = 0; line != 40; line++ )
        {
          char s[64];
          sprintf(s, "\"LINE_%02d\": %d, \r\n", line, line * 1000);
          output_to_all(s);
        }
        output_end();
      }
#ifdef CLOCK_NTP
      if ( m < 2 )
      {
        char utc[64];
        sprintf(utc, "\"utc\":%lu, \"clock\":\"ntp\"", wall_clock_at(shot.shot_ms));
        CHECK(serial_out.find(utc) != std::string::npos, "%s: no %s\n%s", what[m], utc, serial_out.c_str());
        long long error_ms = (long long)wall_clock_at(shot.shot_ms) * 1000 - (long long)TRUE_TIME_MS(shot.shot_ms);
        CHECK(error_ms > -1000 && error_ms <= 0, "%s: shot time %lld ms off", what[m], error_ms);
      }
#endif
      int sends = count_sends();
      CHECK(serial_out.size() > 20 && esp.sent_to[0] == serial_out && esp.sent_to[2] == serial_out,
            "%s: PC got\n%s\nUSB got\n%s", what[m], esp.sent_to[0].c_str(), serial_out.c_str());
      CHECK(esp.sent_to.count(1) == 0, "%s: sent to connection 1, which has no PC", what[m]);
      CHECK(display_port.out == serial_out, "%s: display port got something else", what[m]);
      if ( m < 2 )
      {
        CHECK(sends == 2, "%s: %d AT+CIPSEND for 2 PCs, not 1 each", what[m], sends);
      }
      else
      {
        int pieces = (int)(serial_out.size() + WIFI_BATCH_SIZE - 2) / (WIFI_BATCH_SIZE - 1);
        CHECK(sends == 2 * pieces, "%s: %zu bytes in %d AT+CIPSEND for 2 PCs, not %d each", what[m], serial_out.size(), sends, pieces);
      }
      printf("  %s: %zu bytes, %d AT+CIPSEND for 2 PCs\n", what[m], serial_out.size(), sends);
    }

    /*
     * Outside output_begin() and output_end() a piece goes at once
     */
    esp.commands.clear();
    char keep_alive[] = "{\"KEEP_ALIVE\":3}";
    output_to_all(keep_alive);
    CHECK(count_sends() == 2, "Keep alive: %d AT+CIPSEND, not sent at once", count_sends());
  }

#ifdef NTP_RECHECK
  /*
   * Every 10 minutes the time server is asked again, without touching
   * the PC's connection.  This board's oscillator is 0.73 % slow; two
   * answers 10 minutes apart show it and take it out.
   */
  {
    true_rate = 1.0073;
    start("RangeNet", "secret99", range);
    esp01_connect[0] = true;
    auto run_for = [](unsigned long ms) { while ( ms-- ) { tick(); esp.deliver(); esp.ready.clear(); } };
    auto starts = []() { int n = 0; for ( const std::string& c : esp.commands ) n += c.compare(0, 11, "AT+CIPSTART") == 0; return n; };
    auto error_ms = []() { return (long long)wall_clock_unix_ms_at(now_ms) - (long long)TRUE_TIME_MS(now_ms); };

    run_for(5UL * 60 * 1000);
    esp.commands.clear();
    esp01_time_check();
    CHECK(starts() == 0, "Recheck: asked again after 5 minutes");
    CHECK(error_ms() < -2000, "Recheck: a 0.73 %% slow clock is only %lld ms behind after 5 minutes", error_ms());

    run_for(5UL * 60 * 1000);
    esp01_time_check();
    CHECK(starts() == 1, "Recheck: %d requests at 10 minutes", starts());
    CHECK(wall_clock_rate() > 7100 && wall_clock_rate() < 7500, "Recheck: rate %ld ppm, not about 7300", wall_clock_rate());
    for ( const std::string& c : esp.commands )
    {
      CHECK(c.compare(0, 11, "AT+CIPSTART") == 0 || c.compare(0, 11, "AT+CIPSEND=") == 0 || c == "AT+CIPCLOSE=4",
            "Recheck: also sent %s", c.c_str());
    }
    CHECK(esp01_connect[0] && esp.closed.empty(), "Recheck: PC disconnected");

    run_for(10UL * 60 * 1000 - 1);
    CHECK(error_ms() > -100 && error_ms() < 100, "Recheck: %lld ms off 10 minutes after measuring the rate", error_ms());
    esp01_time_check();
    CHECK(starts() == 1, "Recheck: asked before 10 minutes were up");
    run_for(1);
    esp01_time_check();
    CHECK(starts() == 2, "Recheck: %d requests after 20 minutes, not 2", starts());
    printf("  Recheck: clock rate %ld ppm, %lld ms off after 20 minutes\n", wall_clock_rate(), error_ms());

    /*
     * No answer at 30 minutes: ask again a minute later, not 10
     */
    esp.network.ntp = NTP_SILENT;
    run_for(NTP_RECHECK);
    esp01_time_check();
    CHECK(starts() == 3 && esp01_ntp_failures == 1, "Retry: %d requests, %u failures", starts(), esp01_ntp_failures);
    esp.network.ntp = NTP_GOOD;
    run_for(NTP_RETRY);
    esp01_time_check();
    CHECK(starts() == 4 && esp01_ntp_failures == 0, "Retry: not asked again after a minute (%d requests)", starts());
    CHECK(error_ms() > -100 && error_ms() < 100, "Retry: %lld ms off", error_ms());
    true_rate = 1.0;

    /*
     * No internet: stop after 3 failures, so the scores are not held up
     */
    Network offline = range;
    offline.ntp = NTP_NO_NET;
    start("RangeNet", "secret99", offline);
    for ( int i = 0; i != 5; i++ )
    {
      run_for(NTP_RECHECK);
      esp01_time_check();
    }
    CHECK(starts() == 3, "No internet: %d tries in an hour, not 3", starts());
    CHECK(esp01_ntp_failures == 3, "No internet: %u failures", esp01_ntp_failures);

    /*
     * Not on a joined network: never asked
     */
    start("", "", range);
    run_for(NTP_RECHECK);
    esp01_time_check();
    CHECK(starts() == 0, "No SSID: asked the time server");
  }
#endif

#ifdef RESEND_WAIT
  /*
   * Use the real receive parser, not simulated connection callbacks:
   * client traffic arriving during NTP must survive every AT wait.
   */
  {
    auto idle = []() { for (int i = 0; i != 100; i++) { tick(); esp.deliver(); esp01_receive(); } };
    auto drain = []() {
      std::string text;
      for (int i = 0; i != 1000; i++)
      {
        esp01_receive();
        while (esp01_available()) text += esp01_read();
        if (esp01_deferred_in == esp01_deferred_out && aux_spool_available() == 0) break;
      }
      return text;
    };
    std::string command = "{\"VERSION\":7}";
    // Include strings that would fool an AT response matcher if TCP data
    // were not separated before matching, and more than the 32-byte queue.
    std::string payload = "{\"WIFI_SSID\":\"ERROR OK +IPD,4,48:" + std::string(90, 'x') + "\"}";
    for (int failure = 0; failure != 3; failure++)
    {
      Network network = range;
      start("RangeNet", "secret99", network);
      idle();
      esp01_resend_link = -1;
      esp01_connect[1] = true;
      esp.network.ntp = failure == 1 ? NTP_LOST_ONCE : failure == 2 ? NTP_NO_NET : NTP_GOOD;
      esp.ntp_requests = 0;
      esp01_ntp_tick = 0;
      esp.send(10, "0,CONNECT\r\n+IPD,0,13:" + command);
      std::string frame = "+IPD,0," + std::to_string(payload.size()) + ":" + payload;
      esp.send(55, frame.substr(0, 9));
      esp.send(56, frame.substr(9));
      esp.send(83, "1,CLOSED\r\n");  // Coincides with the final close/OK on a good exchange
      esp01_time_check();
      CHECK(!esp01_ntp_overflow, "NTP traffic: defer buffer overflowed");
      CHECK(drain() == command + payload, "NTP traffic: client bytes changed or disappeared (case %d)", failure);
      CHECK(esp01_connect[0] && !esp01_connect[1] && esp01_resend_link == 0,
            "NTP traffic: connection events lost (case %d)", failure);
      CHECK(esp.ntp_requests == (failure == 1 ? 2 : failure == 2 ? 0 : 1),
            "NTP traffic: client payload confused the NTP exchange (case %d)", failure);
      CHECK(!esp01_receiving, "NTP traffic: receiver left in a partial frame");
    }

    // Do not start NTP halfway through a frame already being received.
    start("RangeNet", "secret99", range);
    idle();
    esp.ready.insert(esp.ready.end(), {'+', 'I', 'P'});
    esp01_receive();
    size_t commands = esp.commands.size();
    esp01_ntp_tick = 0;
    esp01_time_check();
    CHECK(esp.commands.size() == commands, "NTP traffic: lookup started in a split client header");
    esp.send(1, "D,0,13:" + command);
    tick();
    CHECK(drain() == command, "NTP traffic: split client header was lost");
    // Too much for the buffer: only that frame goes, not the CONNECT before it or the frame after
    start("RangeNet", "secret99", range);
    idle();
    esp01_resend_link = -1;
    esp01_connect[0] = false;
    esp.ntp_requests = 0;
    esp01_ntp_tick = 0;
    std::string big = "{\"NAME_ID\":\"" + std::string(NTP_DEFER_SIZE, 'y') + "\"}";
    esp.send(10, "0,CONNECT\r\n+IPD,0," + std::to_string(big.size()) + ":" + big + "+IPD,0,13:" + command);
    esp01_time_check();
    CHECK(esp01_ntp_overflow, "NTP overflow: a frame bigger than the buffer was not noticed");
    CHECK(drain() == command, "NTP overflow: the frame after the big one was lost or the big one kept");
    CHECK(esp01_connect[0] && esp01_resend_link == 0, "NTP overflow: the CONNECT before the big frame was lost");
    CHECK(esp.ntp_requests == 1, "NTP overflow: %d NTP requests", esp.ntp_requests);

    printf("  NTP traffic: preserved reconnects, closes and split client frames through replies, retries and DNS failure\n");
  }

  /*
   * Shots fired while the PC is away go to it when it connects again,
   * oldest first, over WiFi only, and once.  Not into a new session.
   */
  {
    static unsigned int number;
    auto fire = [](bool miss) {                 // What aquire() and reduce() do with a shot
      shot_record_t* r = &record[this_shot];
      memset(r, 0, sizeof(*r));
      r->shot_number = ++number;
      shot_number = number + 1;
      r->xphys_mm = number;
      r->yphys_mm = -1.5;
      r->shot_time = 1000UL * number;
      r->shot_ms = now_ms;
      last_shot = this_shot;
      this_shot = (this_shot + 1) % SHOT_STRING;
      send_shot(&record[last_shot], miss ? SENT_MISS : SENT_SCORE);
      last_shot = this_shot;
    };
    auto connects = [](int link) {              // What esp01_receive() does on n,CONNECT
      esp01_connect[link] = true;
      send_state[link] = SEND_OFF;
      esp01_resend_link = link;
      tick();                                   // A shot and a connection are not in the same ms
      esp01_session_ms = now_ms;
      timer_new(&esp01_resend_tick, RESEND_WAIT);
    };
    auto wait = [](unsigned long ms) { while ( ms-- ) { tick(); esp.deliver(); esp.ready.clear(); } };
    auto shots = [](const std::string& text) { // The shot numbers in text, in order
      std::string list;
      for ( size_t at = text.find("\"shot\":"); at != std::string::npos; at = text.find("\"shot\":", at + 1) )
      {
        list += (list.empty() ? "" : ",") + std::to_string(atoi(text.c_str() + at + 7));
      }
      return list;
    };
    auto owed = []() { int n = 0; for ( int i = 0; i != SHOT_STRING; i++ ) n += record[i].owed; return n; };

    start("RangeNet", "secret99", range);
    memset(record, 0, sizeof(record));
    this_shot = last_shot = 7;                  // Part way round
    number = 0;

    esp01_connect[0] = true;                    // The PC is there
    fire(false); fire(false);
    CHECK(shots(esp.sent_to[0]) == "1,2" && owed() == 0, "PC there: got %s, %d owed", shots(esp.sent_to[0]).c_str(), owed());

    esp01_connect[0] = false;                   // Out of range
    serial_out.clear();
    display_port.out.clear();
    fire(false); fire(true); fire(false);
    std::string usb = serial_out;
    CHECK(shots(usb) == "3,4,5" && owed() == 3, "PC away: USB got %s, %d owed", shots(usb).c_str(), owed());

    connects(1);                                // Back, on another connection
    esp.sent_to.clear();
    serial_out.clear();
    display_port.out.clear();
    echoes = 0;
    esp01_resend_check();
    CHECK(esp.sent_to.empty() && echoes == 0, "Came back: sent at once, before a new session could say so");
    wait(RESEND_WAIT);
    esp01_resend_check();
    CHECK(echoes == 1, "Came back: settings sent %u times", echoes);
    CHECK(esp.sent_to[1] == usb, "Came back: PC got\n%s\nnot what USB got\n%s", esp.sent_to[1].c_str(), usb.c_str());
    CHECK(esp.sent_to[1].find("\"shot\":4, \"miss\":1") != std::string::npos, "Came back: the miss is not a miss");
    CHECK(shots(serial_out).empty() && display_port.out.empty(), "Came back: USB and display got them again\n%s", serial_out.c_str());
    CHECK(serial_out.find("Sent 3 shots") != std::string::npos, "Came back: not logged\n%s", serial_out.c_str());
    CHECK(owed() == 0 && esp01_resend_link < 0, "Came back: %d still owed", owed());
    esp.sent_to.clear();
    fire(false);
    wait(RESEND_WAIT);
    esp01_resend_check();
    CHECK(shots(esp.sent_to[1]) == "6", "Came back: then got %s, not just 6", shots(esp.sent_to[1]).c_str());

    /*
     * Connected by hand: the PC client asks for the VERSION and starts a
     * new session.  The shots before don't belong in it.
     */
    esp01_connect[1] = false;
    fire(false); fire(false);
    connects(1);
    esp.sent_to.clear();
    serial_out.clear();
    wait(800);
    esp01_new_session();                        // {"VERSION":7}
    echoes = 0;
    wait(RESEND_WAIT);
    esp01_resend_check();
    CHECK(echoes == 1 && esp.sent_to.empty(), "New session: settings sent %u times, shots %s", echoes, shots(esp.sent_to[1]).c_str());
    fire(false);
    CHECK(shots(esp.sent_to[1]) == "9" && owed() == 0, "New session: got %s, not just 9", shots(esp.sent_to[1]).c_str());
    CHECK(serial_out.find("2 earlier shots not sent") != std::string::npos, "New session: not logged\n%s", serial_out.c_str());
    esp01_new_session();                        // Asked again later: nothing to do with a connection
    CHECK(serial_out.find("0 earlier") == std::string::npos, "New session: logged nothing dropped");

    /*
     * Connected without the wait (n,CONNECT lost): owed shots go before the next one
     */
    esp01_connect[1] = false;
    fire(false);
    esp01_connect[1] = true;
    esp.sent_to.clear();
    fire(false);
    CHECK(shots(esp.sent_to[1]) == "10,11", "Next shot: got %s, not 10,11", shots(esp.sent_to[1]).c_str());

    /*
     * A shot during the wait stays behind the older shots; USB gets it at once
     */
    esp01_connect[1] = false;
    fire(false);
    connects(1);
    esp.sent_to.clear();
    serial_out.clear();
    display_port.out.clear();
    fire(false);
    CHECK(esp.sent_to[1].empty(), "Shot in the wait: live shot overtook the backlog");
    CHECK(shots(serial_out) == "13" && shots(display_port.out) == "13", "Shot in the wait: local outputs did not get 13");
    wait(RESEND_WAIT);
    esp01_resend_check();
    CHECK(shots(esp.sent_to[1]) == "12,13" && owed() == 0, "Shot in the wait: got %s, not 12,13", shots(esp.sent_to[1]).c_str());

    /*
     * The PC drops again while getting them: the rest wait for the next time
     */
    esp01_connect[1] = false;
    fire(false); fire(false);
    esp.network.link = LINK_NO_ACK;
    connects(1);
    wait(RESEND_WAIT);
    esp.sent_to.clear();
    esp01_resend_check();
    CHECK(owed() == 2 && !esp01_connect[1], "Dropped again: %d owed, connected %d", owed(), esp01_connect[1]);
    esp.network.link = LINK_GOOD;
    connects(0);
    wait(RESEND_WAIT);
    esp.sent_to.clear();
    esp01_resend_check();
    CHECK(shots(esp.sent_to[0]) == "14,15" && owed() == 0, "Dropped again: then got %s, not 14,15", shots(esp.sent_to[0]).c_str());

    /*
     * Away for 25 shots: the last 20 come back
     */
    esp01_connect[0] = false;
    for ( int i = 0; i != 25; i++ ) fire(i % 7 == 3);
    connects(0);
    wait(RESEND_WAIT);
    esp.sent_to.clear();
    esp.commands.clear();
    esp01_resend_check();
    std::string expect;
    for ( int i = 21; i <= 40; i++ ) expect += (expect.empty() ? "" : ",") + std::to_string(i);
    CHECK(shots(esp.sent_to[0]) == expect, "25 away: got %s", shots(esp.sent_to[0]).c_str());
    CHECK(count_sends() == 20, "25 away: %d AT+CIPSEND for 20 shots", count_sends());

    /*
     * Owed means no PC got it: a second PC coming back gets nothing
     */
    esp01_connect[0] = true;
    esp01_connect[2] = false;
    fire(false);
    connects(2);
    wait(RESEND_WAIT);
    esp.sent_to.clear();
    esp01_resend_check();
    CHECK(esp.sent_to.empty() && owed() == 0, "Second PC: got %s", shots(esp.sent_to[2]).c_str());

    /*
     * Misses not sent (SEND_MISS 0) are not owed
     */
    json_send_miss = 0;
    esp01_connect[0] = esp01_connect[2] = false;
    fire(true);
    CHECK(owed() == 0, "SEND_MISS 0: an unsent miss is owed");
    json_send_miss = 1;

    // VERSION drops only the old session's backlog.  Shots captured
    // during the handshake are held too, and belong to the new session.
    esp01_connect[0] = esp01_connect[1] = esp01_connect[2] = false;
    fire(false);
    connects(0);
    esp.sent_to.clear();
    fire(false);
    unsigned int fresh = number;
    esp01_new_session();
    wait(RESEND_WAIT);
    esp01_resend_check();
    CHECK(shots(esp.sent_to[0]) == std::to_string(fresh) && owed() == 0,
          "New session: held live shot was dropped or old backlog replayed: %s", shots(esp.sent_to[0]).c_str());

    /*
     * Shot numbers are no guide: TEST 29 is always 99, rapid fire starts
     * again at 1.  Before the connection is the old session's, after is the new.
     */
    esp01_connect[0] = false;
    number = 98; fire(false);                   // TEST 29
    number = 98; fire(false);
    number = 40; fire(false);                   // Before rapid fire
    connects(0);
    esp.sent_to.clear();
    number = 0; fire(false);                    // Rapid fire starts at 1
    number = 98; fire(false);                   // TEST 29 again
    esp01_new_session();
    wait(RESEND_WAIT);
    esp01_resend_check();
    CHECK(shots(esp.sent_to[0]) == "1,99" && owed() == 0, "Shot numbers: new session got %s, not 1,99", shots(esp.sent_to[0]).c_str());

    /*
     * A second PC connects while the first stays: shots held during the
     * wait go to both, once each
     */
    esp01_connect[0] = true;
    esp01_connect[1] = esp01_connect[2] = false;
    number = 200;
    connects(2);
    esp.sent_to.clear();
    fire(false);
    CHECK(esp.sent_to.empty(), "Second PC: live shot not held during the wait");
    wait(RESEND_WAIT);
    esp01_resend_check();
    CHECK(shots(esp.sent_to[0]) == "201" && shots(esp.sent_to[2]) == "201" && owed() == 0,
          "Second PC: first PC got %s, second got %s, not 201 each", shots(esp.sent_to[0]).c_str(), shots(esp.sent_to[2]).c_str());
    printf("  Resend: missed shots sent on reconnect, oldest first, not into a new session\n");
  }
#endif

  /*
   * Token ring: the esp01 is left alone
   */
  esp.reset(range);
  json_token = 1;
  esp01_init();
  CHECK(esp.commands.empty(), "Token ring: %zu commands sent", esp.commands.size());

  if ( failures == 0 )
  {
    printf("PASS: WiFi joins WIFI_SSID as FET-<name>.local, escapes , \" and \\, falls back to FET-<name> when it can't join, gives up a stuck send within 8 s,\n"
           "      and sends a score to each PC in one piece\n");
  }
  return failures != 0;
}
