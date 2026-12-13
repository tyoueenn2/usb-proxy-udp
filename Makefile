LDFLAG=-lusb-1.0 -pthread -ljsoncpp
CXX ?= g++
CXXFLAGS += -std=c++17 -MMD -MP

ifndef CFLAGS
	ifeq ($(TARGET),Debug)
		CFLAGS=-Wall -Wextra -g
	else
		CFLAGS=-Wall -Wextra -O2
	endif
endif

.PHONY: all clean test
all: usb-proxy usb-replay

usb-proxy: usb-proxy.o host-raw-gadget.o device-libusb.o proxy.o misc.o udp_server.o mouse_mixer.o usb_capture.o
	$(CXX) $^ $(LDFLAG) -o $@

usb-replay: usb_replay.o host-raw-gadget.o udp_server.o mouse_mixer.o usb_capture.o
	$(CXX) $^ -pthread -ljsoncpp -o $@

%.o: %.cpp %.h
	$(CXX) $(CFLAGS) $(CXXFLAGS) -c $<

%.o: %.cpp
	$(CXX) $(CFLAGS) $(CXXFLAGS) -c $<

tests/device-discovery-test: tests/device_discovery_test.cpp device-libusb.o
	$(CXX) -std=c++17 -Wall -Wextra -Werror -I. $^ -lusb-1.0 -pthread -o $@

test: all tests/device-discovery-test
	$(CXX) -std=c++17 -Wall -Wextra -Werror -I. tests/config_check_test.cpp -ljsoncpp -o tests/config-check-test
	./tests/config-check-test
	$(CXX) -std=c++17 -Wall -Wextra -Werror -I. tests/config_file_test.cpp -ljsoncpp -o tests/config-file-test
	./tests/config-file-test
	timeout 15s ./tests/device-discovery-test
	$(CXX) -std=c++17 -Wall -Wextra -Werror -I. tests/protocol_test.cpp -o tests/protocol-test
	./tests/protocol-test
	$(CXX) -std=c++17 -Wall -Wextra -Werror -I. tests/transfer_queue_test.cpp -o tests/transfer-queue-test
	./tests/transfer-queue-test
	$(CXX) -std=c++17 -Wall -Wextra -Werror -I. tests/click_protocol_test.cpp -o tests/click-protocol-test
	./tests/click-protocol-test
	$(CXX) -std=c++17 -Wall -Wextra -Werror -I. tests/telemetry_test.cpp -o tests/telemetry-test
	./tests/telemetry-test
	$(CXX) -std=c++17 -Wall -Wextra -Werror -I. tests/session_tracker_test.cpp -o tests/session-tracker-test
	./tests/session-tracker-test
	$(CXX) -std=c++17 -Wall -Wextra -Werror -I. tests/upx_replay_test.cpp -o tests/upx-replay-test
	./tests/upx-replay-test
	$(CXX) -std=c++17 -Wall -Wextra -Werror -DMOUSE_MIXER_TEST_STUBS -I. -Itests tests/mixer_test.cpp mouse_mixer.cpp -pthread -o tests/mixer-test
	./tests/mixer-test
	$(CXX) -std=c++17 -Wall -Wextra -I. tests/udp_test.cpp udp_server.cpp mouse_mixer.cpp usb_capture.cpp -pthread -ljsoncpp -o tests/udp-test
	./tests/udp-test
	$(CXX) -std=c++17 -Wall -Wextra -I. tests/replay_test.cpp usb_capture.cpp -pthread -ljsoncpp -o tests/replay-test
	./tests/replay-test
	$(CXX) -std=c++17 -Wall -Wextra -I. tests/ep0_lifecycle_test.cpp proxy.o device-libusb.o host-raw-gadget.o misc.o mouse_mixer.o usb_capture.o -Wl,--wrap=ioctl,--wrap=libusb_set_configuration,--wrap=libusb_claim_interface,--wrap=libusb_release_interface $(LDFLAG) -o tests/ep0-lifecycle-test
	timeout 15s ./tests/ep0-lifecycle-test
	python3 -m unittest discover -v -s tests -p 'test_*.py'

-include $(wildcard *.d)

clean:
	-rm *.o
	-rm usb-proxy
	-rm -f usb-replay tests/replay-test tests/ep0-lifecycle-test tests/device-discovery-test
	-rm -f *.d tests/config-check-test tests/config-file-test tests/protocol-test tests/transfer-queue-test tests/click-protocol-test tests/telemetry-test tests/session-tracker-test tests/upx-replay-test tests/mixer-test tests/udp-test
