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

struct Network
{
  std::string ssid;
  std::string pwd;
  bool        answers = true;                   // false: the join never comes back
  bool        noisy   = false;                  // Reports WIFI ... lines during setup
  bool        mdns    = true;                   // false: AT firmware without AT+MDNS
  int         link    = LINK_GOOD;              // How AT+CIPSEND goes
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
  template <typename T> void print(T value) { print(std::to_string(value).c_str()); }

  void put(char c)
  {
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
      send(1, "\r\nOK\r\n> ");
      data_left = len;                          // The next len bytes are data, acknowledged or not
      data_conn = connection;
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

static void esp01_flush(void) { while ( aux_spool_available() != 0 ) aux_spool_read(); }
static bool esp01_join(void);
static void esp01_start_AP(void);
static void esp01_print_escaped(char* s);
static void esp01_start_mDNS(void);
void esp01_close(unsigned int connection);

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
    shot.shot_time = 1234;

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
