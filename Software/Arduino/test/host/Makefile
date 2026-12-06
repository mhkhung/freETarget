# Host unit tests for the Arduino firmware, on a computer with a C++
# compiler: make
#
#   make                       build and run the tests
#   make SKETCH=<folder>       test another copy of the sketch
#   make clean                 remove the test binaries

CXX    ?= c++
SKETCH ?= ../../freETarget
CXXFLAGS := -std=c++11 -g -I. -Istub -I$(SKETCH) -fsanitize=address,undefined -w

.PHONY: test clean

test: test_json test_compute_hit test_nonvol test_esp01
	./test_json
	./test_compute_hit
	./test_nonvol
	./test_esp01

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
	python3 extract.py $(SKETCH) esp-01 esp01_init esp01_reset esp01_is_present wait_message_t wait_message esp01_waitOK \
	        esp01_join? esp01_start_AP? esp01_print_escaped? esp01_start_mDNS? esp01_hostname? esp01_myIP \
	        MAX_RETRY SEND_OFF SEND_BUSY SEND_WAIT SEND_ERROR esp01_close esp01_send > esp01_host.inc
	python3 extract.py $(SKETCH) gpio WIFI_BATCH_SIZE? wifi_batch? wifi_batch_len? wifi_batch_depth? \
	        wifi_send_all? wifi_flush? output_begin? output_end? output_to_all > esp01_gpio_host.inc
	python3 extract.py $(SKETCH) compute_hit send_score send_miss > esp01_score_host.inc
	$(CXX) $(CXXFLAGS) -o $@ test_esp01.cpp

clean:
	rm -rf test_json test_json.dSYM json_host.inc test_compute_hit test_compute_hit.dSYM compute_hit_host.inc \
	       test_nonvol test_nonvol.dSYM nonvol_host.inc \
	       test_esp01 test_esp01.dSYM esp01_host.inc esp01_gpio_host.inc esp01_score_host.inc
