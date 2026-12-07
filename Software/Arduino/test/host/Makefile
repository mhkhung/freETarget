# Host unit tests for the Arduino firmware, on a computer with a C++
# compiler: make
#
#   make                       build and run the tests
#   make SKETCH=<folder>       test another copy of the sketch
#   make clean                 remove the test binaries

CXX    ?= c++
SKETCH ?= ../../freETarget
CXXFLAGS := -std=c++11 -g -I. -Istub -I$(SKETCH) -fsanitize=address,undefined -w

# wall_clock.ino, or nothing in sketches from before the time of day
CLOCK_EXTRACT = if [ -f $(SKETCH)/wall_clock.ino ]; then python3 extract.py $(SKETCH) wall_clock \
	          wall_clock_unix_ms wall_clock_ms wall_clock_src wall_clock_ppm wall_clock_ntp_unix_ms wall_clock_ntp_millis \
	          wall_clock_ntp_valid WALL_CLOCK_RATE_MIN WALL_CLOCK_RATE_MAX days_from_civil civil_from_days wall_clock_earliest \
	          wall_clock_unix_ms_at wall_clock_set wall_clock_at wall_clock_rate wall_clock_source wall_clock_source_name \
	          wall_clock_from_client wall_clock_show; \
	        else true; fi

.PHONY: test clean

test: test_json test_compute_hit test_nonvol test_esp01 $(if $(wildcard $(SKETCH)/wall_clock.ino),test_wall_clock)
	./test_json
	./test_compute_hit
	./test_nonvol
	./test_esp01
	$(if $(wildcard $(SKETCH)/wall_clock.ino),./test_wall_clock)

test_json: test_json.cpp arduino_stub.h extract.py $(wildcard $(SKETCH)/*.ino $(SKETCH)/*.h)
	python3 extract.py $(SKETCH) > json_host.inc
	$(CXX) $(CXXFLAGS) -o $@ test_json.cpp

test_compute_hit: test_compute_hit.cpp arduino_stub.h extract.py $(wildcard $(SKETCH)/*.ino $(SKETCH)/*.h)
	python3 extract.py $(SKETCH) compute_hit > compute_hit_host.inc
	$(CXX) $(CXXFLAGS) -o $@ test_compute_hit.cpp

test_nonvol: test_nonvol.cpp arduino_stub.h extract.py $(wildcard $(SKETCH)/*.ino $(SKETCH)/*.h)
	python3 extract.py $(SKETCH) nonvol update_nonvol > nonvol_host.inc
	$(CXX) $(CXXFLAGS) -o $@ test_nonvol.cpp

test_esp01: test_esp01.cpp arduino_stub.h extract.py $(wildcard $(SKETCH)/*.ino $(SKETCH)/*.h)
	python3 extract.py $(SKETCH) esp-01 NTP_DEFER_SIZE esp01_deferred esp01_deferred_in esp01_ntp_active esp01_ntp_overflow \
	        esp01_ntp_prefix esp01_ntp_prefix_len esp01_ntp_payload esp01_ntp_forward esp01_receiving \
	        esp01_session_ms esp01_deferred_frame esp01_ntp_dropping esp01_in_queue esp01_in_ptr esp01_out_ptr esp01_ntp_frame esp01_ntp_defer esp01_ntp_read esp01_ntp_finish esp01_flush \
	        esp01_init esp01_reset esp01_is_present wait_message_t wait_message esp01_waitOK \
	        esp01_join? esp01_start_AP? esp01_print_escaped? esp01_start_mDNS? esp01_hostname? esp01_myIP \
	        MAX_RETRY SEND_OFF SEND_BUSY SEND_WAIT SEND_ERROR esp01_close esp01_send \
	        NTP_SIZE? NTP_TX_TIME? NTP_TO_UNIX? NTP_TRIES? NTP_WAIT? esp01_ntp? esp01_wait_for? \
	        NTP_RECHECK? NTP_RETRY? NTP_MAX_FAILURES? esp01_time_check? esp01_set_time? \
	        RESEND_WAIT? esp01_resend? esp01_resend_check? esp01_new_session? esp01_resend_pending esp01_connected \
	        WAIT_IDLE WAIT_MESSAGE WAIT_CONNECT WAIT_CONNECTION WAIT_SIZE WAIT_DATA IS_UNKNOWN IS_CONNECT IS_CLOSED IS_IPD \
	        s_ipd s_connect s_closed esp01_receive esp01_read esp01_available > esp01_host.inc
	$(CLOCK_EXTRACT) > esp01_clock_host.inc
	python3 extract.py $(SKETCH) gpio WIFI_BATCH_SIZE? wifi_batch? wifi_batch_len? wifi_batch_depth? \
	        wifi_reached? wifi_only? wifi_send_all? wifi_flush? output_begin? output_reached_wifi? output_wifi_only? \
	        output_end? output_to_all > esp01_gpio_host.inc
	python3 extract.py $(SKETCH) compute_hit send_utc? send_score send_miss send_shot? > esp01_score_host.inc
	$(CXX) $(CXXFLAGS) -o $@ test_esp01.cpp

test_wall_clock: test_wall_clock.cpp arduino_stub.h extract.py $(wildcard $(SKETCH)/*.ino $(SKETCH)/*.h)
	$(CLOCK_EXTRACT) > clock_host.inc
	$(CXX) $(CXXFLAGS) -o $@ test_wall_clock.cpp

clean:
	rm -rf test_json test_json.dSYM json_host.inc test_compute_hit test_compute_hit.dSYM compute_hit_host.inc \
	       test_nonvol test_nonvol.dSYM nonvol_host.inc \
	       test_esp01 test_esp01.dSYM esp01_host.inc esp01_gpio_host.inc esp01_score_host.inc esp01_clock_host.inc \
	       test_wall_clock test_wall_clock.dSYM clock_host.inc
