#include "host-raw-gadget.h"
#include "device-libusb.h"
#include "proxy.h"
#include "misc.h"
#include "udp_server.h"
#include "usb_capture.h"
#include "config_check.h"
#include <cerrno>
#include <cstdlib>

int verbose_level = 0;
std::atomic<bool> please_stop_ep0{false};
std::atomic<bool> please_stop_eps{false};
static_assert(std::atomic<bool>::is_always_lock_free);

bool injection_enabled = false;
int debug_level = 0; // 0=off, 1=basic, 2=detailed, 3=full hex dumps
std::string injection_file = "injection.json";
Json::Value injection_config;

bool customized_config_enabled = false;
std::string customized_config_file = "config.json";
bool reset_device_before_proxy = true;
bool bmaxpacketsize0_must_greater_than_64 = true;

void usage(FILE* stream) {
	fputs(R"(Usage: usb-proxy [options]

USB passthrough
  --device NAME            Gadget controller (default dummy_udc.0)
  --driver NAME            Gadget driver (default dummy_udc)
  --vendor_id HEX          Filter by USB vendor ID, e.g. 046d
  --product_id HEX         Filter by USB product ID
  --descriptor_file PATH   Save descriptors (default usb_descriptors.json)
  --record_usb PATH        Record enumeration and initial reports to a new JSONL file

Optional settings
  --enable_injection       Listen for mouse commands on UDP 12345
  --injection_file PATH    Rules for --enable_injection (default injection.json)
  --enable_customized_config
                           Read config.json from the current directory

Diagnostics
  --check-config           Check options and enabled JSON files without opening USB or UDP
  --debug_level 0..3       Off, basic, detailed or hex dump
  -v, --verbose            Increase verbosity
  -h, --help               Show this help

Without device filters the first matching USB device is selected.
)", stream);
}

void handle_signal(int signum) {
	if (signum != SIGTERM && signum != SIGINT) return;
	if (please_stop_ep0.exchange(true, std::memory_order_relaxed)) _exit(1);
	please_stop_eps.store(true, std::memory_order_relaxed);
}

static bool parse_number(const char* text, int base, unsigned long limit, int& result) {
	char* end = nullptr;
	errno = 0;
	const auto value = std::strtoul(text, &end, base);
	if (errno || end == text || *end || std::strchr(text, '-') || value > limit)
		return false;
	result = int(value);
	return true;
}

int setup_host_usb_desc() {
	host_device_desc.device = {
		.bLength =		device_device_desc.bLength,
		.bDescriptorType =	device_device_desc.bDescriptorType,
		.bcdUSB =		device_device_desc.bcdUSB,
		.bDeviceClass =		device_device_desc.bDeviceClass,
		.bDeviceSubClass =	device_device_desc.bDeviceSubClass,
		.bDeviceProtocol =	device_device_desc.bDeviceProtocol,
		.bMaxPacketSize0 =	device_device_desc.bMaxPacketSize0,
		.idVendor =		device_device_desc.idVendor,
		.idProduct =		device_device_desc.idProduct,
		.bcdDevice =		device_device_desc.bcdDevice,
		.iManufacturer =	device_device_desc.iManufacturer,
		.iProduct =		device_device_desc.iProduct,
		.iSerialNumber =	device_device_desc.iSerialNumber,
		.bNumConfigurations =	device_device_desc.bNumConfigurations,
	};

	int bNumConfigurations = device_device_desc.bNumConfigurations;
	host_device_desc.configs = new struct raw_gadget_config[bNumConfigurations];
	for (int i = 0; i < bNumConfigurations; i++) {
		struct usb_config_descriptor temp_config = {
			.bLength =		device_config_desc[i]->bLength,
			.bDescriptorType =	device_config_desc[i]->bDescriptorType,
			.wTotalLength =		device_config_desc[i]->wTotalLength,
			.bNumInterfaces =	device_config_desc[i]->bNumInterfaces,
			.bConfigurationValue =	device_config_desc[i]->bConfigurationValue,
			.iConfiguration = 	device_config_desc[i]->iConfiguration,
			.bmAttributes =		device_config_desc[i]->bmAttributes,
			.bMaxPower =		device_config_desc[i]->MaxPower,
		};
		host_device_desc.configs[i].config = temp_config;

		int bNumInterfaces = device_config_desc[i]->bNumInterfaces;
		struct raw_gadget_interface *temp_interfaces =
			new struct raw_gadget_interface[bNumInterfaces];
		for (int j = 0; j < bNumInterfaces; j++) {
			int num_altsetting = device_config_desc[i]->interface[j].num_altsetting;
			struct raw_gadget_altsetting *temp_altsettings =
				new struct raw_gadget_altsetting[num_altsetting];
			for (int k = 0; k < num_altsetting; k++) {
				const struct libusb_interface_descriptor temp_device_altsetting =
					device_config_desc[i]->interface[j].altsetting[k];
				struct usb_interface_descriptor temp_host_altsetting = {
					.bLength =		temp_device_altsetting.bLength,
					.bDescriptorType =	temp_device_altsetting.bDescriptorType,
					.bInterfaceNumber =	temp_device_altsetting.bInterfaceNumber,
					.bAlternateSetting =	temp_device_altsetting.bAlternateSetting,
					.bNumEndpoints =	temp_device_altsetting.bNumEndpoints,
					.bInterfaceClass =	temp_device_altsetting.bInterfaceClass,
					.bInterfaceSubClass =	temp_device_altsetting.bInterfaceSubClass,
					.bInterfaceProtocol =	temp_device_altsetting.bInterfaceProtocol,
					.iInterface =		temp_device_altsetting.iInterface,
				};
				temp_altsettings[k].interface = temp_host_altsetting;

				if (!temp_device_altsetting.bNumEndpoints) {
					printf("InterfaceNumber %x AlternateSetting %x has no endpoint, skip\n",
						temp_device_altsetting.bInterfaceNumber,
						temp_device_altsetting.bAlternateSetting);
					temp_altsettings[k].endpoints = NULL;
					continue;
				}

				int bNumEndpoints = temp_device_altsetting.bNumEndpoints;
				struct raw_gadget_endpoint *temp_endpoints =
					new struct raw_gadget_endpoint[bNumEndpoints];
				for (int l = 0; l < bNumEndpoints; l++) {
					struct usb_endpoint_descriptor temp_endpoint = {
						.bLength =		temp_device_altsetting.endpoint[l].bLength,
						.bDescriptorType =	temp_device_altsetting.endpoint[l].bDescriptorType,
						.bEndpointAddress =	temp_device_altsetting.endpoint[l].bEndpointAddress,
						.bmAttributes =		temp_device_altsetting.endpoint[l].bmAttributes,
						.wMaxPacketSize =	temp_device_altsetting.endpoint[l].wMaxPacketSize,
						.bInterval =		temp_device_altsetting.endpoint[l].bInterval,
						.bRefresh =		temp_device_altsetting.endpoint[l].bRefresh,
						.bSynchAddress = 	temp_device_altsetting.endpoint[l].bSynchAddress,
					};
					temp_endpoints[l].endpoint = temp_endpoint;
					temp_endpoints[l].thread_read = 0;
					temp_endpoints[l].thread_write = 0;
					memset((void *)&temp_endpoints[l].thread_info, 0,
						sizeof(temp_endpoints[l].thread_info));
					temp_endpoints[l].thread_info.ep_num = -1;
				}
				temp_altsettings[k].endpoints = temp_endpoints;
			}
			temp_interfaces[j].altsettings = temp_altsettings;
			temp_interfaces[j].num_altsettings = device_config_desc[i]->interface[j].num_altsetting;
			temp_interfaces[j].current_altsetting = 0;

		}
		host_device_desc.configs[i].interfaces = temp_interfaces;
	}

	host_device_desc.current_config = 0;

	return 0;
}

int main(int argc, char **argv)
{
	const char *device = "dummy_udc.0";
	const char *driver = "dummy_udc";
	int vendor_id = -1;
	int product_id = -1;
	std::string descriptor_file = "usb_descriptors.json";
	std::string recording_file;

	struct sigaction action;
	memset(&action, 0, sizeof(struct sigaction));
	action.sa_handler = handle_signal;
	sigaction(SIGTERM, &action, NULL);
	sigaction(SIGINT, &action, NULL);

	bool check_config = false;
	int opt, lopt, loidx;
	const char *optstring = "hv";
	const struct option long_options[] = {
		{"check-config", no_argument, &lopt, 13},
		{"help", no_argument, &lopt, 1},
		{"verbose", no_argument, &lopt, 2},
		{"device", required_argument, &lopt, 3},
		{"driver", required_argument, &lopt, 4},
		{"vendor_id", required_argument, &lopt, 5},
		{"product_id", required_argument, &lopt, 6},
		{"enable_injection", no_argument, &lopt, 7},
		{"injection_file", required_argument, &lopt, 8},
		{"enable_customized_config", no_argument, &lopt, 9},
		{"debug_level", required_argument, &lopt, 10},
		{"descriptor_file", required_argument, &lopt, 11},
		{"record_usb", required_argument, &lopt, 12},
		{0, 0, 0, 0}
	};
	while ((opt = getopt_long(argc, argv, optstring, long_options, &loidx)) != -1) {
		if(opt == 0)
			opt = lopt;
		switch (opt) {
		case 'h':
		case 1:
			usage(stdout);
			return 0;
		case 'v':
			verbose_level++;
			break;
		case 13:
			check_config = true;
			break;
		case 2:
			verbose_level++;
			break;
		case 3:
			device = optarg;
			break;
		case 4:
			driver = optarg;
			break;
		case 5:
			if (!parse_number(optarg, 16, 0xffff, vendor_id)) {
				fprintf(stderr, "Invalid --vendor_id: expected a 16-bit hexadecimal value\n");
				return 1;
			}
			break;
		case 6:
			if (!parse_number(optarg, 16, 0xffff, product_id)) {
				fprintf(stderr, "Invalid --product_id: expected a 16-bit hexadecimal value\n");
				return 1;
			}
			break;
		case 7:
			injection_enabled = true;
			break;
		case 8:
			injection_file = optarg;
			break;
		case 9:
			customized_config_enabled = true;
			break;
		case 10:
			if (!parse_number(optarg, 10, 3, debug_level)) {
				fprintf(stderr, "Invalid --debug_level: expected 0-3\n");
				return 1;
			}
			break;
		case 11:
			descriptor_file = optarg;
			break;
		case 12:
			recording_file = optarg;
			break;

		default:
			usage(stderr);
			return 1;
		}
	}
	if (optind < argc) {
		fprintf(stderr, "Unexpected argument '%s'. Run usb-proxy --help for options.\n", argv[optind]);
		return 1;
	}
	printf("USB controller  %s (%s)\n", device, driver);
	printf("Device filter   ");
	if (vendor_id < 0) printf("any vendor"); else printf("vendor %04x", unsigned(vendor_id));
	if (product_id < 0) printf(", any product\n"); else printf(", product %04x\n", unsigned(product_id));
	printf("Mouse commands  %s\n", injection_enabled ? "UDP 12345 requested" : "off (USB passthrough)");
	printf("Descriptors     %s\n", descriptor_file.c_str());
	if (!recording_file.empty()) printf("Recording       %s\n", recording_file.c_str());

	if (injection_enabled) {
		const auto issue = proxy_config::read(injection_file, true, injection_config);
		if (!issue.empty()) {
			fprintf(stderr, "%s\n", issue.c_str());
			return 1;
		}
		printf("Injection rules %s (checked)\n", injection_file.c_str());
		if (!UdpServer::check_config()) return 1;
	} else if (injection_file != "injection.json") {
		fprintf(stderr, "Warning: --injection_file is ignored without --enable_injection.\n");
	}

	if (customized_config_enabled) {
		Json::Value customized_config;
		const auto issue = proxy_config::read(customized_config_file, false, customized_config);
		if (!issue.empty()) {
			fprintf(stderr, "%s\n", issue.c_str());
			return 1;
		}
		printf("Custom settings %s (checked)\n", customized_config_file.c_str());

		if (customized_config["reset_device_before_proxy"] == false) {
			printf("reset_device_before_proxy set to false\n");
			reset_device_before_proxy = false;
		}
		if (customized_config["bmaxpacketsize0_must_greater_than_64"] == false) {
			printf("bmaxpacketsize0_must_greater_than_64 set to false\n");
			bmaxpacketsize0_must_greater_than_64 = false;
		}
	}

	if (check_config) {
		puts("Options and enabled JSON files passed. USB, UDP and output paths were not tested.");
		return 0;
	}
	if(!recording_file.empty() && !capture_open(recording_file)) {
		fprintf(stderr,"Cannot create recording (file exists or is not writable): %s\n",recording_file.c_str());return 1;
	}
	puts("Waiting for a matching USB device. Press Ctrl+C to stop.");
	fflush(stdout);
	while (!please_stop_ep0 && connect_device(vendor_id, product_id)) {
		disconnect_device();
		if (!please_stop_ep0) sleep(1);
	}
	if (please_stop_ep0) {
		disconnect_device();
		capture_close();
		return 0;
	}
	printf("Device opened successfully\n");

	setup_host_usb_desc();
	printf("Setup USB config successfully\n");

	// Save USB descriptors to file
	saveUsbDescriptors(descriptor_file);

	int fd = usb_raw_open();
	int physical_speed=libusb_get_device_speed(libusb_get_device(dev_handle));
	// dwc2 does not provide low-speed device mode; use full speed for low-speed mice.
	usb_raw_init(fd, physical_speed==LIBUSB_SPEED_HIGH?USB_SPEED_HIGH:USB_SPEED_FULL, driver, device);
	usb_raw_run(fd);

	UdpServer udp_server(12345);
	const bool started = !injection_enabled || udp_server.start();
	if (started) {
		puts(injection_enabled ? "Running with UDP 12345. Press Ctrl+C to stop." :
		                         "USB passthrough running. Press Ctrl+C to stop.");
		fflush(stdout);
		ep0_loop(fd);
	} else {
		fprintf(stderr, "Could not start UDP 12345. Check the error above and any other running proxy.\n");
	}

	udp_server.stop();
	udp_server.join();

	close(fd);

	int bNumConfigurations = device_device_desc.bNumConfigurations;
	for (int i = 0; i < bNumConfigurations; i++) {
		int bNumInterfaces = device_config_desc[i]->bNumInterfaces;
		for (int j = 0; j < bNumInterfaces; j++) {
			int num_altsetting = device_config_desc[i]->interface[j].num_altsetting;
			for (int k = 0; k < num_altsetting; k++) {
				if (host_device_desc.configs[i].interfaces[j].altsettings[k].endpoints) {
					delete[] host_device_desc.configs[i].interfaces[j].altsettings[k].endpoints;
				}
			}
			delete[] host_device_desc.configs[i].interfaces[j].altsettings;
		}
		delete[] host_device_desc.configs[i].interfaces;
	}
	delete[] host_device_desc.configs;
	disconnect_device();
	capture_close();
	return started ? 0 : 1;
}
