#include "device-libusb.h"
#include "host-raw-gadget.h"
#include "proxy.h"

#include <cassert>
#include <cerrno>
#include <cstdarg>
#include <iostream>
#include <sys/ioctl.h>

// Provide the process globals and substitute only the hardware calls reached by
// the production EP0 loop. Endpoint threads, queues and joins are real.
int verbose_level = 0, debug_level = 0;
std::atomic<bool> please_stop_ep0{false}, please_stop_eps{false};
bool injection_enabled = false, bmaxpacketsize0_must_greater_than_64 = true;
bool reset_device_before_proxy = false;
Json::Value injection_config;
namespace {
int event_index = 0;
int enabled = 0, disabled = 0, acknowledgements = 0;
std::vector<int> claimed, released;
}

extern "C" int __wrap_libusb_set_configuration(libusb_device_handle*, int) { return 0; }
extern "C" int __wrap_libusb_claim_interface(libusb_device_handle*, int interface) {
	claimed.push_back(interface);
	return 0;
}
extern "C" int __wrap_libusb_release_interface(libusb_device_handle*, int interface) {
	released.push_back(interface);
	return 0;
}

extern "C" int __wrap_ioctl(int, unsigned long request, ...) {
	switch (request) {
	case USB_RAW_IOCTL_EVENT_FETCH: {
		++event_index;
		if (event_index == 3) {
			please_stop_ep0 = true;
			errno = EINTR;
			return -1;
		}
		va_list args;
		va_start(args, request);
		auto* event = va_arg(args, usb_raw_event*);
		va_end(args);
		const usb_ctrlrequest setup{USB_DIR_OUT, USB_REQ_SET_CONFIGURATION, uint16_t(event_index), 0, 0};
		event->type = USB_RAW_EVENT_CONTROL;
		event->length = sizeof(setup);
		std::memcpy(event->data, &setup, sizeof(setup));
		return 0;
	}
	case USB_RAW_IOCTL_CONFIGURE:
		return 0;
	case USB_RAW_IOCTL_EP0_READ:
		++acknowledgements;
		return 0;
	case USB_RAW_IOCTL_EP_ENABLE:
		return ++enabled;
	case USB_RAW_IOCTL_EP_DISABLE:
		++disabled;
		return 0;
	case USB_RAW_IOCTL_EP_READ:
		errno = ESHUTDOWN;
		return -1;
	default:
		assert(false && "Unexpected gadget operation in EP0 lifecycle");
		return -1;
	}
}

int main() {
	signal(SIGUSR1, SIG_IGN);
	// The two configurations deliberately use different device interfaces.
	raw_gadget_endpoint endpoints[2]{};
	raw_gadget_altsetting settings[2]{};
	raw_gadget_interface interfaces[2]{};
	raw_gadget_config configs[2]{};
	for (int i = 0; i < 2; ++i) {
		endpoints[i].endpoint.bEndpointAddress = 1;
		endpoints[i].endpoint.bmAttributes = USB_ENDPOINT_XFER_BULK;
		settings[i].interface.bInterfaceNumber = 3 + i * 4;
		settings[i].interface.bNumEndpoints = 1;
		settings[i].endpoints = &endpoints[i];
		interfaces[i].num_altsettings = 1;
		interfaces[i].altsettings = &settings[i];
		configs[i].config.bConfigurationValue = i + 1;
		configs[i].config.bNumInterfaces = 1;
		configs[i].interfaces = &interfaces[i];
	}
	host_device_desc.device.bNumConfigurations = 2;
	host_device_desc.configs = configs;

	ep0_loop(-1);
	assert(acknowledgements == 2 && enabled == 2);
	assert((claimed == std::vector<int>{3, 7}));
	assert((released == claimed) && "Reconfiguration and shutdown must release the active USB interfaces");
	assert(disabled == 2 && "Each active endpoint must be joined and disabled");
	for (const auto& endpoint : endpoints)
		assert(!endpoint.thread_read && !endpoint.thread_write && !endpoint.thread_info.mouse_synthetic_pending);

	// A stop before host configuration must leave endpoint resources untouched.
	ep0_loop(-1);
	assert(acknowledgements == 2 && disabled == 2 && released == claimed);
	std::cout << "EP0 configuration switch and interrupted shutdown released all active interfaces and endpoints\n";
}
