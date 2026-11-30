#include "device-libusb.h"

#include <cassert>
#include <chrono>
#include <thread>

// Supply libusb's hardware boundary while running the production selection,
// descriptor ownership, and disconnect code.
struct libusb_context {};
struct libusb_device {};
struct libusb_device_handle {};

int verbose_level = 0;
bool reset_device_before_proxy = false;

namespace {
constexpr uint16_t vendor = 0x1234;
constexpr uint16_t product = 0x5678;
libusb_context context;
libusb_device unreadable, usable;
libusb_device* devices[] = {&unreadable, &usable, nullptr};
libusb_device_handle handle;
int descriptor_attempts = 0;
int rejected_config_frees = 0, usable_config_frees = 0;
int opens = 0, closes = 0, list_frees = 0, context_exits = 0;
}

extern "C" {
int libusb_init(libusb_context** out) {
	*out = &context;
	return LIBUSB_SUCCESS;
}

void libusb_set_debug(libusb_context*, int) {}

ssize_t libusb_get_device_list(libusb_context* ctx, libusb_device*** list) {
	assert(ctx == &context);
	*list = devices;
	return 2;
}

void libusb_free_device_list(libusb_device** list, int unref_devices) {
	assert(list == devices && unref_devices == 1);
	++list_frees;
}

int libusb_get_device_descriptor(libusb_device* device, libusb_device_descriptor* descriptor) {
	assert(device == &unreadable || device == &usable);
	*descriptor = {};
	descriptor->idVendor = vendor;
	descriptor->idProduct = product;
	descriptor->bNumConfigurations = device == &unreadable ? 2 : 1;
	descriptor->bcdDevice = device == &unreadable ? 0x0100 : 0x0200;
	return LIBUSB_SUCCESS;
}

int libusb_get_config_descriptor(libusb_device* device, uint8_t index, libusb_config_descriptor** config) {
	++descriptor_attempts;
	if (device == &unreadable && index == 1)
		return LIBUSB_ERROR_IO;
	assert(index == 0);
	if (device == &usable)
		assert(rejected_config_frees == 1 && "Release partial descriptors before trying the next device");
	*config = new libusb_config_descriptor{};
	(*config)->bConfigurationValue = device == &unreadable ? 1 : 2;
	return LIBUSB_SUCCESS;
}

void libusb_free_config_descriptor(libusb_config_descriptor* config) {
	if (config->bConfigurationValue == 1)
		++rejected_config_frees;
	else {
		assert(config->bConfigurationValue == 2);
		++usable_config_frees;
	}
	delete config;
}

int libusb_open(libusb_device* device, libusb_device_handle** out) {
	assert(device == &usable && "Discovery opened a device with incomplete descriptors");
	++opens;
	*out = &handle;
	return LIBUSB_SUCCESS;
}

int libusb_set_auto_detach_kernel_driver(libusb_device_handle*, int) { return LIBUSB_SUCCESS; }

int libusb_get_configuration(libusb_device_handle*, int* config) {
	*config = 2;
	return LIBUSB_SUCCESS;
}

int libusb_control_transfer(libusb_device_handle*, uint8_t, uint8_t, uint16_t, uint16_t,
                            unsigned char*, uint16_t size, unsigned int) {
	return size;
}

int libusb_hotplug_register_callback(libusb_context*, int, int, int, int, int,
                                    libusb_hotplug_callback_fn, void*, libusb_hotplug_callback_handle* out) {
	*out = 1;
	return LIBUSB_SUCCESS;
}

int libusb_handle_events_timeout_completed(libusb_context*, timeval*, int*) {
	std::this_thread::sleep_for(std::chrono::milliseconds(1));
	return LIBUSB_SUCCESS;
}

void libusb_hotplug_deregister_callback(libusb_context*, libusb_hotplug_callback_handle) {}

void libusb_close(libusb_device_handle* device) {
	assert(device == &handle);
	++closes;
}

void libusb_exit(libusb_context* ctx) {
	assert(ctx == &context);
	++context_exits;
}
}

int main() {
	const int result = connect_device(vendor, product);
	assert(result == LIBUSB_SUCCESS && "An unreadable candidate must not prevent opening the next matching device");
	assert(opens == 1 && dev_handle == &handle);
	assert(descriptor_attempts == 3 && list_frees == 1);
	assert(device_device_desc.bcdDevice == 0x0200 && device_device_desc.bNumConfigurations == 1);
	assert(device_config_desc && device_config_desc[0]->bConfigurationValue == 2);
	assert(rejected_config_frees == 1 && usable_config_frees == 0);

	disconnect_device();
	assert(!dev_handle && !device_config_desc);
	assert(closes == 1 && context_exits == 1);
	assert(rejected_config_frees == 1 && usable_config_frees == 1);
	puts("USB discovery skipped incomplete descriptors and opened the next matching device");
}
