#include "device-libusb.h"
#include <memory>
libusb_device_handle 		*dev_handle;
libusb_context 			*context = NULL;

struct libusb_device_descriptor		device_device_desc;
struct libusb_config_descriptor		**device_config_desc;

namespace {
pthread_t hotplug_monitor_thread;
pthread_t control_thread;
bool monitoring = false;
std::atomic<bool> monitor_stop{false};
libusb_hotplug_callback_handle callback_handle = -1;

void free_configurations(libusb_config_descriptor** configs, int count) {
	for (int i = 0; i < count; ++i)
		if (configs[i]) libusb_free_config_descriptor(configs[i]);
	delete[] configs;
}

int hotplug_callback(libusb_context*, libusb_device* device, libusb_hotplug_event, void*) {
	if (device == libusb_get_device(dev_handle)) {
		printf("Hotplug event: device disconnected, stopping proxy...\n");
		pthread_kill(control_thread, SIGINT);
	}
	return 0;
}

void* hotplug_monitor(void*) {
	while (!monitor_stop.load()) {
		timeval timeout{0, 100000};
		const int result = libusb_handle_events_timeout_completed(context, &timeout, nullptr);
		if (result < 0 && result != LIBUSB_ERROR_INTERRUPTED) {
			fprintf(stderr, "USB hotplug event processing failed: %s\n",
			        libusb_strerror(static_cast<libusb_error>(result)));
			pthread_kill(control_thread, SIGINT);
			break;
		}
	}
	return nullptr;
}
}

int connect_device(int vendor_id, int product_id) {
	int result = libusb_init(&context);
	if (result < 0) {
		fprintf(stderr, "Init error: %s\n", libusb_strerror(static_cast<libusb_error>(result)));
		return result;
	}
	libusb_set_debug(context, 3);

	libusb_device** devices = nullptr;
	const auto count = libusb_get_device_list(context, &devices);
	if (count < 0) {
		fprintf(stderr, "Error retrieving device list: %s\n",
		        libusb_strerror(static_cast<libusb_error>(count)));
		return int(count);
	}
	const auto free_devices = [](libusb_device** list) { libusb_free_device_list(list, 1); };
	const std::unique_ptr<libusb_device*, decltype(free_devices)> list(devices, free_devices);
	if (verbose_level)
		printf("%zd Devices in list\n", count);

	libusb_device* found = nullptr;
	for (ssize_t i = 0; i < count; ++i) {
		auto* device = devices[i];
		libusb_device_descriptor descriptor{};
		if (libusb_get_device_descriptor(device, &descriptor) != LIBUSB_SUCCESS ||
		    descriptor.bDeviceClass == LIBUSB_CLASS_HUB ||
		    (vendor_id != -1 && vendor_id != descriptor.idVendor) ||
		    (product_id != -1 && product_id != descriptor.idProduct))
			continue;

		const int config_count = descriptor.bNumConfigurations;
		const auto cleanup = [config_count](libusb_config_descriptor** configs) {
			free_configurations(configs, config_count);
		};
		std::unique_ptr<libusb_config_descriptor*[], decltype(cleanup)> configs(
			new libusb_config_descriptor*[config_count]{}, cleanup);
		int index = 0;
		for (; index < config_count; ++index) {
			result = libusb_get_config_descriptor(device, index, &configs[index]);
			if (result != LIBUSB_SUCCESS) {
				fprintf(stderr, "Error retrieving configuration %d: %s\n", index,
				        libusb_strerror(static_cast<libusb_error>(result)));
				break;
			}
		}
		if (index != config_count)
			continue;

		found = device;
		device_device_desc = descriptor;
		device_config_desc = configs.release();
		break;
	}
	if (!found) {
		if (verbose_level) printf("Target device not found\n");
		return LIBUSB_ERROR_NO_DEVICE;
	}

	result = libusb_open(found, &dev_handle);
	if (result != LIBUSB_SUCCESS) {
		if (verbose_level)
			fprintf(stderr, "Error opening device handle: %s\n",
			        libusb_strerror(static_cast<libusb_error>(result)));
		return result;
	}
	result = libusb_set_auto_detach_kernel_driver(dev_handle, 0);
	if (result != LIBUSB_SUCCESS) {
		fprintf(stderr, "libusb_set_auto_detach_kernel_driver() failed: %s\n",
				libusb_strerror((libusb_error)result));
		return result;
	}

	int config = 0;
	result = libusb_get_configuration(dev_handle, &config);
	if (result != LIBUSB_SUCCESS) {
		fprintf(stderr, "libusb_get_configuration() failed: %s\n",
				libusb_strerror((libusb_error)result));
		return result;
	}

	for (int i = 0; i < device_device_desc.bNumConfigurations; i++) {
		if (device_config_desc[i]->bConfigurationValue != config)
			continue;
		for (int j = 0; j < device_config_desc[i]->bNumInterfaces; j++)
			libusb_detach_kernel_driver(dev_handle, j);
	}

	if (reset_device_before_proxy) {
		result = libusb_reset_device(dev_handle);
		if (result != LIBUSB_SUCCESS) {
			fprintf(stderr, "libusb_reset_device() failed: %s\n",
					libusb_strerror((libusb_error)result));
			return result;
		}
	}

	//check that device is responsive
	unsigned char unused[4];
	result = libusb_get_string_descriptor(dev_handle, 0, 0, unused, sizeof(unused));
	if (result < 0) {
		fprintf(stderr, "Device unresponsive: %s\n",
				libusb_strerror((libusb_error)result));
		return result;
	}


	result = libusb_hotplug_register_callback(context, LIBUSB_HOTPLUG_EVENT_DEVICE_LEFT,
		0, device_device_desc.idVendor, device_device_desc.idProduct,
		LIBUSB_HOTPLUG_MATCH_ANY, hotplug_callback, nullptr, &callback_handle);
	if (result != LIBUSB_SUCCESS) {
		fprintf(stderr, "Error registering USB hotplug callback: %s\n",
		        libusb_strerror(static_cast<libusb_error>(result)));
		return result;
	}
	control_thread = pthread_self();
	monitor_stop = false;
	result = pthread_create(&hotplug_monitor_thread, nullptr, hotplug_monitor, nullptr);
	if (result != 0) {
		fprintf(stderr, "Error starting USB hotplug monitor: %s\n", strerror(result));
		return result;
	}
	monitoring = true;
	return 0;
}

void disconnect_device() {
	if (monitoring) {
		monitor_stop = true;
		pthread_join(hotplug_monitor_thread, nullptr);
		monitoring = false;
	}
	if (callback_handle != -1) {
		libusb_hotplug_deregister_callback(context, callback_handle);
		callback_handle = -1;
	}
	if (dev_handle) {
		libusb_close(dev_handle);
		dev_handle = nullptr;
	}
	if (device_config_desc) {
		free_configurations(device_config_desc, device_device_desc.bNumConfigurations);
		device_config_desc = nullptr;
	}
	if (context) {
		libusb_exit(context);
		context = nullptr;
	}
}

void reset_device() {
	int result = libusb_reset_device(dev_handle);
	if (result != LIBUSB_SUCCESS) {
		fprintf(stderr, "Error resetting device: %s\n",
				libusb_strerror((libusb_error)result));
	}
}

void set_configuration(int configuration) {
	int result = libusb_set_configuration(dev_handle, configuration);
	if (result != LIBUSB_SUCCESS) {
		fprintf(stderr, "Error setting configuration(%d): %s\n",
				configuration, libusb_strerror((libusb_error)result));
	}
}

void claim_interface(int interface) {
	int result = libusb_claim_interface(dev_handle, interface);
	if (result != LIBUSB_SUCCESS) {
		fprintf(stderr, "Error claiming interface(%d): %s\n",
				interface, libusb_strerror((libusb_error)result));
	}
}

void release_interface(int interface) {
	int result = libusb_release_interface(dev_handle, interface);
	if (result != LIBUSB_SUCCESS && result != LIBUSB_ERROR_NOT_FOUND) {
		fprintf(stderr, "Error releasing interface(%d): %s\n",
				interface, libusb_strerror((libusb_error)result));
	}
}

void set_interface_alt_setting(int interface, int altsetting) {
	int result = libusb_set_interface_alt_setting(dev_handle, interface, altsetting);
	if (result != LIBUSB_SUCCESS) {
		fprintf(stderr, "Error setting interface altsetting(%d, %d): %s\n",
				interface, altsetting, libusb_strerror((libusb_error)result));
	}
}

int control_request(const usb_ctrlrequest *setup_packet, int *nbytes,
			unsigned char **dataptr, int timeout) {
	int result = libusb_control_transfer(dev_handle,
					setup_packet->bRequestType, setup_packet->bRequest,
					setup_packet->wValue, setup_packet->wIndex, *dataptr,
					setup_packet->wLength, timeout);

	if (result < 0) {
		if (verbose_level) {
			fprintf(stderr, "Error sending setup packet: %s\n",
					libusb_strerror((libusb_error)result));
		}
		if (result == LIBUSB_ERROR_PIPE)
			return -1;
		return result;
	}
	else {
		if (verbose_level)
			printf("Control transfer succeed\n");
	}

	*nbytes = result;
	return 0;
}

int send_data(uint8_t endpoint, uint8_t attributes, uint8_t *dataptr,
			int length, int timeout) {
	int transferred;
	int attempt = 0;
	int result = LIBUSB_SUCCESS;

	bool incomplete_transfer = false;

	switch (attributes & USB_ENDPOINT_XFERTYPE_MASK) {
	case USB_ENDPOINT_XFER_CONTROL:
		fprintf(stderr, "Can't send on a control endpoint.\n");
		break;
	case USB_ENDPOINT_XFER_ISOC:
		if (verbose_level)
			fprintf(stderr, "Isochronous(write) endpoint EP%02x unhandled.\n", endpoint);
		break;
	case USB_ENDPOINT_XFER_BULK:
		do {
			result = libusb_bulk_transfer(dev_handle, endpoint, dataptr, length, &transferred, timeout);
			//TODO retry transfer if incomplete
			if (transferred != length) {
				fprintf(stderr, "Incomplete Bulk transfer on EP%02x for attempt %d. length(%d), transferred(%d)\n",
					endpoint, attempt, length, transferred);
				incomplete_transfer = true;
			}
			if (result == LIBUSB_SUCCESS) {
				if (incomplete_transfer)
					printf("Resent Bulk transfer on EP%02x for attempt %d. length(%d), transferred(%d)\n",
						endpoint, attempt, length, transferred);
				if (verbose_level > 2)
					printf("Sent %d bytes (Bulk) to EP%02x\n", transferred, endpoint);
			}
			if ((result == LIBUSB_ERROR_PIPE || result == LIBUSB_ERROR_TIMEOUT))
				libusb_clear_halt(dev_handle, endpoint);

			attempt++;
		} while ((result == LIBUSB_ERROR_PIPE || result == LIBUSB_ERROR_TIMEOUT || transferred != length)
					&& attempt < MAX_ATTEMPTS);
		break;
	case USB_ENDPOINT_XFER_INT:
		result = libusb_interrupt_transfer(dev_handle, endpoint, dataptr, length, &transferred, timeout);

		if (transferred != length)
			fprintf(stderr, "Incomplete Interrupt transfer on EP%02x\n", endpoint);
		if (result == LIBUSB_SUCCESS && verbose_level > 2)
			printf("Sent %d bytes (Int) to libusb EP%02x\n", transferred, endpoint);
		break;
	}
	if (result != LIBUSB_SUCCESS) {
		fprintf(stderr, "Transfer error sending on EP%02x: %s\n",
				endpoint, libusb_strerror((libusb_error)result));
	}
	return result;
}

void iso_transfer_callback(struct libusb_transfer *transfer) {
	int *iso_completed = (int *)transfer->user_data;
	*iso_completed = 1;
}

int receive_data(uint8_t endpoint, uint8_t attributes, uint16_t maxPacketSize,
			uint8_t **dataptr, int *length, int timeout) {
	int result = LIBUSB_SUCCESS;
	struct libusb_transfer *transfer;
	int iso_completed, iso_packets;

	int attempt = 0;
	switch (attributes & USB_ENDPOINT_XFERTYPE_MASK) {
	case USB_ENDPOINT_XFER_CONTROL:
		fprintf(stderr, "Can't read on a control endpoint.\n");
		break;
	case USB_ENDPOINT_XFER_ISOC:
		*dataptr = new uint8_t[maxPacketSize];
		// We could retrieve multiple packets at a time, but then we
		// would need to split the received data submit each packet
		// separately via Raw Gadget. So retrieve only one packet for
		// simplicity.
		iso_packets = 1;
		transfer = libusb_alloc_transfer(iso_packets);
		if (!transfer) {
			fprintf(stderr, "Failed to allocate libusb_transfer.\n");
			result = LIBUSB_ERROR_OTHER;
		}
		iso_completed = 0;
		libusb_fill_iso_transfer(transfer, dev_handle, endpoint, *dataptr, maxPacketSize,
					iso_packets, iso_transfer_callback, &iso_completed, timeout);
		libusb_set_iso_packet_lengths(transfer, maxPacketSize / iso_packets);
		result = libusb_submit_transfer(transfer);
		if (result != LIBUSB_SUCCESS) {
			libusb_free_transfer(transfer);
			break;
		}
		while (!iso_completed)
			libusb_handle_events_completed(NULL, &iso_completed);
		*length = 0;
		for (int i = 0; i < iso_packets; i++)
			*length += transfer->iso_packet_desc[i].actual_length;
		if (result == LIBUSB_SUCCESS && verbose_level > 2)
			printf("Received iso data(%d) bytes\n", *length);
		libusb_free_transfer(transfer);
		break;
	case USB_ENDPOINT_XFER_BULK:
		*dataptr = new uint8_t[maxPacketSize * 8];
		do {
			result = libusb_bulk_transfer(dev_handle, endpoint, *dataptr, maxPacketSize, length, timeout);
			if (result == LIBUSB_SUCCESS && verbose_level > 2)
				printf("Received bulk data(%d) bytes\n", *length);
			if ((result == LIBUSB_ERROR_PIPE || result == LIBUSB_ERROR_TIMEOUT))
				libusb_clear_halt(dev_handle, endpoint);

			attempt++;
		} while ((result == LIBUSB_ERROR_PIPE || result == LIBUSB_ERROR_TIMEOUT) && attempt < MAX_ATTEMPTS);
		break;
	case USB_ENDPOINT_XFER_INT:
		*dataptr = new uint8_t[maxPacketSize];
		result = libusb_interrupt_transfer(dev_handle, endpoint, *dataptr, maxPacketSize, length, timeout);
		if (result == LIBUSB_SUCCESS && verbose_level > 2)
			printf("Received int data(%d) bytes\n", *length);
		break;
	}

	if (result != LIBUSB_SUCCESS) {
		fprintf(stderr, "Transfer error receiving on EP%02x: %s\n",
				endpoint, libusb_strerror((libusb_error)result));
	}

	return result;
}
