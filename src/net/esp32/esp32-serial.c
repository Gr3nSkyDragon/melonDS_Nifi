/* Copyright (c) 2026 mgba_ldn contributors
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#include "esp32-serial.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>

struct Esp32Serial {
	HANDLE handle;
};

static struct Esp32Serial* _platformOpen(const char* name, unsigned baud) {
	char path[64];
	snprintf(path, sizeof(path), "\\\\.\\%s", name);
	HANDLE handle = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
	if (handle == INVALID_HANDLE_VALUE) {
		return NULL;
	}
	DCB dcb;
	memset(&dcb, 0, sizeof(dcb));
	dcb.DCBlength = sizeof(dcb);
	if (!GetCommState(handle, &dcb)) {
		CloseHandle(handle);
		return NULL;
	}
	dcb.BaudRate = baud;
	dcb.ByteSize = 8;
	dcb.Parity = NOPARITY;
	dcb.StopBits = ONESTOPBIT;
	dcb.fBinary = TRUE;
	dcb.fOutxCtsFlow = FALSE;
	dcb.fOutxDsrFlow = FALSE;
	dcb.fDtrControl = DTR_CONTROL_ENABLE; // a USB CDC device often only talks once it sees DTR
	dcb.fRtsControl = RTS_CONTROL_DISABLE; // RTS/DTR edges are what ESP32 auto-reset watches; leave RTS low
	dcb.fOutX = FALSE;
	dcb.fInX = FALSE;
	dcb.fAbortOnError = FALSE;
	SetCommState(handle, &dcb); // not fatal: a USB CDC endpoint ignores most of this
	COMMTIMEOUTS timeouts;
	memset(&timeouts, 0, sizeof(timeouts));
	timeouts.ReadIntervalTimeout = MAXDWORD; // ReadFile returns immediately with whatever is there
	timeouts.WriteTotalTimeoutConstant = 2000;
	SetCommTimeouts(handle, &timeouts);
	SetupComm(handle, 1 << 16, 1 << 16);
	PurgeComm(handle, PURGE_RXCLEAR | PURGE_TXCLEAR);

	struct Esp32Serial* port = calloc(1, sizeof(*port));
	if (!port) {
		CloseHandle(handle);
		return NULL;
	}
	port->handle = handle;
	return port;
}

static void _platformClose(struct Esp32Serial* port) {
	if (!port) {
		return;
	}
	CloseHandle(port->handle);
	free(port);
}

static int _platformRead(struct Esp32Serial* port, uint8_t* buffer, size_t capacity) {
	DWORD got = 0;
	if (!ReadFile(port->handle, buffer, (DWORD) capacity, &got, NULL)) {
		return -1;
	}
	return (int) got;
}

static bool _platformWrite(struct Esp32Serial* port, const void* data, size_t length) {
	const uint8_t* bytes = data;
	while (length) {
		DWORD put = 0;
		if (!WriteFile(port->handle, bytes, (DWORD) length, &put, NULL) || !put) {
			return false;
		}
		bytes += put;
		length -= put;
	}
	return true;
}

// Whether a COM port of that name exists right now. The registry keeps entries for unplugged devices, but the port's
// device name only exists while it is plugged in. Asking for the name (rather than opening the port) leaves the board
// alone: opening a native USB Serial/JTAG port can reset the chip, and a port another program has open still counts.
static bool _portPresent(const char* name) {
	char target[512];
	return QueryDosDeviceA(name, target, sizeof(target)) != 0;
}

// Adds the COM ports of present USB devices whose enumeration name (HKLM\SYSTEM\CurrentControlSet\Enum\USB\<name>)
// starts with `prefix` to `out` (skipping names already there) until it holds `max`. A composite device appears as
// VID_xxxx&PID_yyyy&MI_00 (its interface 0 is the serial function), a plain one without the MI_ suffix; both start with
// the vendor id. Each has one key per physical instance, whose Device Parameters hold the PortName.
static void _listPortsForVendor(const char* prefix, const char* description, struct Esp32SerialPortInfo* out, size_t max, size_t* count) {
	HKEY usb;
	if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SYSTEM\\CurrentControlSet\\Enum\\USB", 0, KEY_READ, &usb) != ERROR_SUCCESS) {
		return;
	}
	char device[256];
	for (DWORD d = 0; *count < max; ++d) {
		DWORD length = sizeof(device);
		if (RegEnumKeyExA(usb, d, device, &length, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) {
			break;
		}
		if (_strnicmp(device, prefix, strlen(prefix)) != 0) {
			continue;
		}
		char devicePath[400];
		snprintf(devicePath, sizeof(devicePath), "SYSTEM\\CurrentControlSet\\Enum\\USB\\%s", device);
		HKEY deviceKey;
		if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, devicePath, 0, KEY_READ, &deviceKey) != ERROR_SUCCESS) {
			continue;
		}
		char instance[256];
		for (DWORD i = 0; *count < max; ++i) {
			DWORD instanceLength = sizeof(instance);
			if (RegEnumKeyExA(deviceKey, i, instance, &instanceLength, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) {
				break;
			}
			char path[700];
			snprintf(path, sizeof(path), "%s\\%s\\Device Parameters", devicePath, instance);
			HKEY params;
			if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, path, 0, KEY_READ, &params) != ERROR_SUCCESS) {
				continue;
			}
			char name[64] = {0};
			DWORD size = sizeof(name) - 1;
			DWORD type = 0;
			bool have = RegQueryValueExA(params, "PortName", NULL, &type, (LPBYTE) name, &size) == ERROR_SUCCESS && type == REG_SZ;
			RegCloseKey(params);
			if (!have || strlen(name) >= sizeof(out->name) || !_portPresent(name)) {
				continue;
			}
			bool duplicate = false;
			for (size_t j = 0; j < *count && !duplicate; ++j) {
				duplicate = !_stricmp(out[j].name, name);
			}
			if (!duplicate) {
				snprintf(out[*count].name, sizeof(out->name), "%s", name);
				snprintf(out[*count].description, sizeof(out->description), "%s", description);
				++*count;
			}
		}
		RegCloseKey(deviceKey);
	}
	RegCloseKey(usb);
}

static size_t _platformListEspressif(struct Esp32SerialPortInfo* out, size_t max) {
	// Boards with a native USB port (the S3/C3/C6 "USB" connector) enumerate as Espressif's own device, which goes first.
	// Boards with only a UART bridge (a single-connector ESP32, or the "UART" connector of a two-port S3 board) show up
	// as whichever bridge chip they carry, so those vendors are tried next. When several are plugged in, auto-detection
	// takes the first; MGBA_RFU_ESP32_PORT (or Emulation > Wireless Adapter > ESP32 board) names one explicitly.
	static const struct {
		const char* prefix;
		const char* description;
	} kVendors[] = {
		{ "VID_303A", "Espressif USB" }, // native USB Serial/JTAG
		{ "VID_10C4", "CP210x" }, // Silicon Labs
		{ "VID_1A86", "CH340/CH9102" }, // WCH
		{ "VID_0403", "FTDI" },
	};
	size_t count = 0;
	for (size_t i = 0; i < sizeof(kVendors) / sizeof(kVendors[0]) && count < max; ++i) {
		_listPortsForVendor(kVendors[i].prefix, kVendors[i].description, out, max, &count);
	}
	return count;
}

static bool _platformFindEspressif(char* out, size_t capacity) {
	struct Esp32SerialPortInfo first;
	if (!_platformListEspressif(&first, 1) || strlen(first.name) >= capacity) {
		return false;
	}
	strcpy(out, first.name);
	return true;
}

static bool _platformFindVendor(uint16_t vendorId, char* out, size_t capacity) {
	char prefix[16];
	snprintf(prefix, sizeof(prefix), "VID_%04X", vendorId);
	struct Esp32SerialPortInfo first;
	size_t count = 0;
	_listPortsForVendor(prefix, "", &first, 1, &count);
	if (!count || strlen(first.name) >= capacity) {
		return false;
	}
	strcpy(out, first.name);
	return true;
}


#elif defined(__APPLE__)

#include <unistd.h>
#include <fcntl.h>
#include <termios.h>
#include <errno.h>
#include <poll.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/serial/IOSerialKeys.h>
#include <sys/ioctl.h>
#include <IOKit/serial/ioss.h>

struct Esp32Serial {
    int fd;
};

static struct Esp32Serial* _platformOpen(const char* name, unsigned baud) {
    int fd = open(name, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) {
        perror("ESP32 serial open");
        return NULL;
    }

    struct termios options;
    if (tcgetattr(fd, &options) != 0) {
        perror("ESP32 tcgetattr");
        close(fd);
        return NULL;
    }

    cfmakeraw(&options);
    options.c_cflag |= CLOCAL | CREAD;
    options.c_cflag &= ~(CSIZE | PARENB | CSTOPB | CRTSCTS | HUPCL);
    options.c_cflag |= CS8;
    options.c_cc[VMIN] = 0;
    options.c_cc[VTIME] = 0;

    cfsetispeed(&options, B115200);
    cfsetospeed(&options, B115200);

    if (tcsetattr(fd, TCSANOW, &options) != 0) {
        perror("ESP32 tcsetattr");
        close(fd);
        return NULL;
    }

    speed_t speed = (speed_t) baud;
    if (ioctl(fd, IOSSIOSPEED, &speed) != 0) {
        perror("ESP32 IOSSIOSPEED");
        close(fd);
        return NULL;
    }

    int rts = TIOCM_RTS;
    int dtr = TIOCM_DTR;
    ioctl(fd, TIOCMBIC, &rts);
    ioctl(fd, TIOCMBIS, &dtr);

    tcflush(fd, TCIOFLUSH);

    struct Esp32Serial* port = calloc(1, sizeof(*port));
    if (!port) {
        close(fd);
        return NULL;
    }

    port->fd = fd;
    fprintf(stderr, "ESP32 macOS: opened %s at %u baud\n", name, baud);
    return port;
}

static void _platformClose(struct Esp32Serial* port) {
    if (!port) return;
    close(port->fd);
    free(port);
}

static int _platformRead(struct Esp32Serial* port,
                         uint8_t* buffer, size_t capacity) {
    ssize_t got = read(port->fd, buffer, capacity);

    if (got < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
            return 0;
        perror("ESP32 serial read");
        return -1;
    }

    return (int) got;
}

static bool _platformWrite(struct Esp32Serial* port,
                           const void* data, size_t length) {
    const uint8_t* bytes = data;

    while (length) {
        ssize_t put = write(port->fd, bytes, length);

        if (put > 0) {
            bytes += put;
            length -= put;
            continue;
        }

        if (put < 0 && errno == EINTR)
            continue;

        if (put == 0 || errno == EAGAIN || errno == EWOULDBLOCK) {
            struct pollfd pfd = { port->fd, POLLOUT, 0 };
            int ready = poll(&pfd, 1, 2000);
            if (ready > 0 && (pfd.revents & POLLOUT))
                continue;
            return false;
        }

        perror("ESP32 serial write");
        return false;
    }

    return true;
}


// Find the USB vendor ID by walking up the I/O Registry.
static bool _usbVendor(io_registry_entry_t service, uint16_t* vendor) {
    CFTypeRef value = IORegistryEntrySearchCFProperty(
        service,
        kIOServicePlane,
        CFSTR("idVendor"),
        kCFAllocatorDefault,
        kIORegistryIterateRecursively | kIORegistryIterateParents
    );

    if (!value)
        return false;

    int number = 0;
    bool valid = CFGetTypeID(value) == CFNumberGetTypeID()
        && CFNumberGetValue((CFNumberRef) value,
                           kCFNumberIntType, &number);

    CFRelease(value);

    if (valid)
        *vendor = (uint16_t) number;

    return valid;
}

static size_t _listPortsForVendor(
    uint16_t vendorId, const char* description,
    struct Esp32SerialPortInfo* out, size_t max) {

    if (!max)
        return 0;

    CFMutableDictionaryRef matching =
        IOServiceMatching(kIOSerialBSDServiceValue);

    if (!matching)
        return 0;

    CFDictionarySetValue(
        matching,
        CFSTR(kIOSerialBSDTypeKey),
        CFSTR(kIOSerialBSDAllTypes)
    );

    io_iterator_t iterator = IO_OBJECT_NULL;

    if (IOServiceGetMatchingServices(
            MACH_PORT_NULL, matching, &iterator) != KERN_SUCCESS)
        return 0;

    size_t count = 0;
    io_object_t service;

    while (count < max &&
           (service = IOIteratorNext(iterator))) {

        uint16_t vendor = 0;

        if (_usbVendor(service, &vendor) &&
            vendor == vendorId) {

            CFTypeRef path =
                IORegistryEntryCreateCFProperty(
                    service,
                    CFSTR(kIOCalloutDeviceKey),
                    kCFAllocatorDefault,
                    0
                );

            if (path) {
                if (CFGetTypeID(path) == CFStringGetTypeID() &&
                    CFStringGetCString(
                        (CFStringRef) path,
                        out[count].name,
                        sizeof(out[count].name),
                        kCFStringEncodingUTF8)) {

                    snprintf(
                        out[count].description,
                        sizeof(out[count].description),
                        "%s", description
                    );

                    ++count;
                }

                CFRelease(path);
            }
        }

        IOObjectRelease(service);
    }

    IOObjectRelease(iterator);
    return count;
}

static size_t _platformListEspressif(
    struct Esp32SerialPortInfo* out, size_t max) {

    static const struct {
        uint16_t vendor;
        const char* description;
    } vendors[] = {
        { 0x303A, "Espressif USB" },
        { 0x10C4, "CP210x" },
        { 0x1A86, "CH340/CH9102" },
        { 0x0403, "FTDI" }
    };

    size_t count = 0;

    for (size_t i = 0;
         i < sizeof(vendors) / sizeof(vendors[0]) &&
         count < max; ++i) {

        count += _listPortsForVendor(
            vendors[i].vendor,
            vendors[i].description,
            out + count,
            max - count
        );
    }

    return count;
}

static bool _platformFindEspressif(char* out, size_t capacity) {
    struct Esp32SerialPortInfo first;

    if (!_platformListEspressif(&first, 1) ||
        strlen(first.name) >= capacity)
        return false;

    strcpy(out, first.name);
    return true;
}

static bool _platformFindVendor(
    uint16_t vendorId, char* out, size_t capacity) {

    struct Esp32SerialPortInfo first;

    if (!_listPortsForVendor(vendorId, "", &first, 1) ||
        strlen(first.name) >= capacity)
        return false;

    strcpy(out, first.name);
    return true;
}


#else

static struct Esp32Serial* _platformOpen(const char* name, unsigned baud) {
	(void) name;
	(void) baud;
	return NULL;
}
static void _platformClose(struct Esp32Serial* port) {
	(void) port;
}
static int _platformRead(struct Esp32Serial* port, uint8_t* buffer, size_t capacity) {
	(void) port;
	(void) buffer;
	(void) capacity;
	return -1;
}
static bool _platformWrite(struct Esp32Serial* port, const void* data, size_t length) {
	(void) port;
	(void) data;
	(void) length;
	return false;
}
static bool _platformFindEspressif(char* out, size_t capacity) {
	(void) out;
	(void) capacity;
	return false;
}
static size_t _platformListEspressif(struct Esp32SerialPortInfo* out, size_t max) {
	(void) out;
	(void) max;
	return 0;
}
static bool _platformFindVendor(uint16_t vendorId, char* out, size_t capacity) {
	(void) vendorId;
	(void) out;
	(void) capacity;
	return false;
}

#endif

// ---- Dispatch ---------------------------------------------------------------------------------------------------
// The backend only ever calls the Esp32Serial* functions below. They forward to whichever implementation is installed:
// the built-in one for this platform (Windows COM port or macOS USB serial; a stub elsewhere) unless a host application - e.g. an Android app
// that owns the USB permission and device handle - replaces it with Esp32SerialSetOps.

static const struct Esp32SerialOps kPlatformOps = {
	_platformOpen,
	_platformClose,
	_platformRead,
	_platformWrite,
	_platformFindEspressif,
};

static const struct Esp32SerialOps* sOps = &kPlatformOps;

void Esp32SerialSetOps(const struct Esp32SerialOps* ops) {
	sOps = ops ? ops : &kPlatformOps;
}

struct Esp32Serial* Esp32SerialOpen(const char* name, unsigned baud) {
	return sOps->open(name, baud);
}

void Esp32SerialClose(struct Esp32Serial* port) {
	sOps->close(port);
}

int Esp32SerialRead(struct Esp32Serial* port, uint8_t* buffer, size_t capacity) {
	return sOps->read(port, buffer, capacity);
}

bool Esp32SerialWrite(struct Esp32Serial* port, const void* data, size_t length) {
	return sOps->write(port, data, length);
}

bool Esp32SerialFindEspressif(char* out, size_t capacity) {
	return sOps->find(out, capacity);
}

bool Esp32SerialFindVendor(uint16_t vendorId, char* out, size_t capacity) {
	return _platformFindVendor(vendorId, out, capacity);
}

size_t Esp32SerialListEspressif(struct Esp32SerialPortInfo* out, size_t max) {
	if (!max) {
		return 0;
	}
	if (sOps == &kPlatformOps) {
		return _platformListEspressif(out, max);
	}
	// A host application's implementation only knows how to find one device: that one is the list.
	memset(out, 0, sizeof(*out));
	return sOps->find(out->name, sizeof(out->name)) ? 1 : 0;
}
