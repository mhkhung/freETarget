/*
 * Runs the Arduino update_nonvol() on settings saved by older firmware.
 *
 * Firmware 4.0.x and 4.1.x saved PAPER_TIME in 10 ms steps; storage version
 * 16 keeps it in milliseconds.  The upgrade multiplied json_paper_time by 10,
 * but read_nonvol() calls it before loading the settings, so it was still 0
 * and the witness paper stopped advancing.
 */
#include "arduino_stub.h"

std::string  serial_out;
SerialStub   Serial, Serial2, Serial3;
uint8_t      eeprom[EEPROM_SIZE + EEPROM_GUARD];
unsigned int eeprom_writes;
EEPROMStub   EEPROM;

#include "freETarget.h"
#include "nonvol.h"
#include "json.h"
#include "token.h"

const json_message JSON[] = {{"", 0, 0, 0, 0, 0, 0}};
const json_message* json_entry(unsigned int i, json_message* e) { *e = JSON[i]; return e; }
int  json_paper_time;                           // Not loaded yet when update_nonvol() runs
bool do_dlt(unsigned int level) { (void)level; return false; }

#include "nonvol_host.inc"

static int failures;
#define CHECK(cond, ...) do { if ( !(cond) ) { failures++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while ( 0 )

int main(void)
{
  int    value;
  double doppler;

  /*
   * Saved by 4.0.18 (storage version 13): PAPER_TIME 40 (400 ms), Z_OFFSET 13
   */
  memset(eeprom, 0xAB, sizeof(eeprom));
  value = 40; EEPROM.put(NONVOL_PAPER_TIME, value);
  value = 13; EEPROM.put(NONVOL_Z_OFFSET, value);
  value = 13; EEPROM.put(NONVOL_PS_VERSION, value);
  update_nonvol(13);

  CHECK(EEPROM.get(NONVOL_PAPER_TIME, value) == 400, "PAPER_TIME 40 became %d, not 400 ms", value);
  CHECK(EEPROM.get(NONVOL_Z_OFFSET, value) == 13, "Z_OFFSET changed to %d", value);
  CHECK(EEPROM.get(NONVOL_DOPPLER, doppler) == 50, "DOPPLER %f", doppler);
  CHECK(EEPROM.get(NONVOL_TOKEN, value) == TOKEN_WIFI, "TOKEN %d", value);
  CHECK(EEPROM.get(NONVOL_PS_VERSION, value) == PS_VERSION, "PS_VERSION %d", value);

  /*
   * Already in milliseconds (100 or more): left alone
   */
  value = 500; EEPROM.put(NONVOL_PAPER_TIME, value);
  update_nonvol(15);
  CHECK(EEPROM.get(NONVOL_PAPER_TIME, value) == 500, "PAPER_TIME 500 became %d", value);

  if ( failures == 0 )
  {
    printf("PASS: Arduino settings from storage version 13 upgrade with PAPER_TIME converted, not zeroed\n");
  }
  return failures != 0;
}
