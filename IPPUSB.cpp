/*
 * IPPUSB.cpp
 * Copyright 2026. Distributed under the terms of the MIT License.
 */


#include "IPPUSB.h"

#include <Autolock.h>
#include <Directory.h>
#include <Entry.h>
#include <Locker.h>
#include <Path.h>
#include <USBKit.h>

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <map>
#include <string>


static const char* kScheme = "ipp-usb://";
static const char* kDeviceRoot = "/dev/bus/usb";

// USB printer class, IPP-USB protocol
static const uint8 kPrinterClass = 7;
static const uint8 kPrinterSubclass = 1;
static const uint8 kIPPUSBProtocol = 4;

static const size_t kTransferSize = 16384;
static const size_t kMaxResponse = 16 * 1024 * 1024;
// A printer that is busy printing may not take more data for a while.
static const bigtime_t kWriteTimeout = 60000000;

// Where Find() last found a printer, by URL, so that not every request has
// to walk the whole USB tree.
static BLocker sDevicePathLock("ipp-usb device paths");
static std::map<BString, BString> sDevicePaths;


BString
IPPUSBPrinter::URL() const
{
	BString url(kScheme);
	char ids[16];
	snprintf(ids, sizeof(ids), "%04x:%04x", vendorID, productID);
	url << ids << "/" << serial;
	return url;
}


BString
IPPUSBPrinter::Name() const
{
	BString name(manufacturer);
	if (name.Length() > 0 && product.Length() > 0
		&& product.IFindFirst(manufacturer) != 0)
		name << " ";
	else
		name = "";
	name << product;
	return name;
}


// #pragma mark - enumeration


bool
IPPUSB::IsUSBURL(const char* url)
{
	return url != NULL && strncasecmp(url, kScheme, strlen(kScheme)) == 0;
}


// Whether an interface (any of its alternates) speaks IPP-USB. Returns the
// alternate index, or -1.
static int32
FindIPPUSBAlternate(const BUSBInterface* interface)
{
	uint32 count = interface->CountAlternates();
	for (uint32 i = 0; i < count; i++) {
		const BUSBInterface* alternate = interface->AlternateAt(i);
		if (alternate == NULL)
			continue;
		if (alternate->Class() == kPrinterClass
			&& alternate->Subclass() == kPrinterSubclass
			&& alternate->Protocol() == kIPPUSBProtocol)
			return i;
	}
	return -1;
}


static bool
HasIPPUSB(BUSBDevice& device)
{
	const BUSBConfiguration* config = device.ActiveConfiguration();
	if (config == NULL)
		return false;
	uint32 count = config->CountInterfaces();
	for (uint32 i = 0; i < count; i++) {
		const BUSBInterface* interface = config->InterfaceAt(i);
		if (interface != NULL && FindIPPUSBAlternate(interface) >= 0)
			return true;
	}
	return false;
}


// Fills `printer` from an opened device; false if it has no IPP-USB.
static bool
ReadPrinter(BUSBDevice& device, const char* path, IPPUSBPrinter& printer)
{
	if (device.IsHub() || !HasIPPUSB(device))
		return false;
	printer.devicePath = path;
	printer.manufacturer = device.ManufacturerString();
	printer.product = device.ProductString();
	printer.serial = device.SerialNumberString();
	printer.vendorID = device.VendorID();
	printer.productID = device.ProductID();
	return true;
}


static void
ScanDirectory(const char* path, std::vector<IPPUSBPrinter>& printers)
{
	BDirectory directory(path);
	if (directory.InitCheck() != B_OK)
		return;
	BEntry entry;
	while (directory.GetNextEntry(&entry) == B_OK) {
		BPath entryPath;
		if (entry.GetPath(&entryPath) != B_OK)
			continue;
		if (entry.IsDirectory()) {
			ScanDirectory(entryPath.Path(), printers);
			continue;
		}
		BUSBDevice device(entryPath.Path());
		if (device.InitCheck() != B_OK)
			continue;

		IPPUSBPrinter printer;
		if (ReadPrinter(device, entryPath.Path(), printer))
			printers.push_back(printer);
	}
}


void
IPPUSB::Enumerate(std::vector<IPPUSBPrinter>& printers)
{
	printers.clear();
	ScanDirectory(kDeviceRoot, printers);
}


bool
IPPUSB::Find(const char* url, IPPUSBPrinter& printer)
{
	if (!IsUSBURL(url))
		return false;
	unsigned int vendor = 0;
	unsigned int product = 0;
	const char* rest = url + strlen(kScheme);
	if (sscanf(rest, "%4x:%4x", &vendor, &product) != 2)
		return false;
	const char* slash = strchr(rest, '/');
	BString serial(slash != NULL ? slash + 1 : "");

	// First try where the printer was last time; walk the whole tree only
	// when it is not there (unplugged, or plugged into another port).
	BString cachedPath;
	{
		BAutolock locker(sDevicePathLock);
		std::map<BString, BString>::const_iterator it = sDevicePaths.find(url);
		if (it != sDevicePaths.end())
			cachedPath = it->second;
	}
	if (cachedPath.Length() > 0) {
		BUSBDevice device(cachedPath.String());
		IPPUSBPrinter candidate;
		if (device.InitCheck() == B_OK
			&& ReadPrinter(device, cachedPath.String(), candidate)
			&& candidate.vendorID == vendor && candidate.productID == product
			&& (serial.Length() == 0 || candidate.serial == serial)) {
			printer = candidate;
			return true;
		}
	}

	std::vector<IPPUSBPrinter> printers;
	Enumerate(printers);
	for (size_t i = 0; i < printers.size(); i++) {
		if (printers[i].vendorID != vendor || printers[i].productID != product)
			continue;
		if (serial.Length() > 0 && printers[i].serial != serial)
			continue;
		printer = printers[i];
		BAutolock locker(sDevicePathLock);
		sDevicePaths[url] = printer.devicePath;
		return true;
	}

	BAutolock locker(sDevicePathLock);
	sDevicePaths.erase(url);
	return false;
}


// #pragma mark - HTTP framing


static std::string
ToLower(const std::string& s)
{
	std::string r(s);
	for (size_t i = 0; i < r.size(); i++)
		r[i] = tolower((unsigned char)r[i]);
	return r;
}


bool
IPPUSB::ParseSize(const char* text, int base, size_t& size)
{
	while (*text == ' ' || *text == '\t')
		text++;
	// strtoul() would also accept a sign, and wrap a negative number
	if (base == 16 ? !isxdigit((unsigned char)*text)
			: !isdigit((unsigned char)*text))
		return false;
	char* end = NULL;
	errno = 0;
	unsigned long value = strtoul(text, &end, base);
	if (errno != 0 || value > kMaxResponse)
		return false;
	// after the number: the end of the line, or a chunk extension
	if (*end != '\0' && strchr(" \t\r\n;", *end) == NULL)
		return false;
	size = value;
	return true;
}


size_t
IPPUSB::CompleteMessageLength(const std::vector<uint8>& data)
{
	if (data.size() < 4)
		return 0;
	std::string text(data.begin(), data.end());
	size_t headerEnd = text.find("\r\n\r\n");
	if (headerEnd == std::string::npos)
		return 0;
	size_t bodyStart = headerEnd + 4;
	std::string header = ToLower(text.substr(0, headerEnd));

	// A length the printer sends that makes no sense ends the message
	// where it is: reading on cannot help, and ParseHTTP() rejects it.
	size_t p = header.find("content-length:");
	if (p != std::string::npos) {
		size_t length;
		if (!ParseSize(header.c_str() + p + 15, 10, length))
			return data.size();
		return data.size() >= bodyStart + length ? bodyStart + length : 0;
	}

	if (header.find("transfer-encoding: chunked") != std::string::npos) {
		size_t pos = bodyStart;
		while (true) {
			size_t lineEnd = text.find("\r\n", pos);
			if (lineEnd == std::string::npos)
				return 0;
			size_t size;
			if (!ParseSize(text.c_str() + pos, 16, size))
				return data.size();
			pos = lineEnd + 2;
			if (size == 0) {
				// optional trailers, then an empty line
				size_t end = text.find("\r\n", pos);
				if (end == std::string::npos)
					return 0;
				if (end == pos)
					return pos + 2;
				end = text.find("\r\n\r\n", pos);
				return end == std::string::npos ? 0 : end + 4;
			}
			pos += size + 2;
			if (pos > data.size())
				return 0;
		}
	}

	// no body length given: the headers are all there is
	return bodyStart;
}


// #pragma mark - exchange


struct TransferArgs {
	const BUSBEndpoint*	endpoint;
	void*				data;
	size_t				length;
	ssize_t				result;
};


static status_t
TransferThread(void* cookie)
{
	TransferArgs* args = (TransferArgs*)cookie;
	args->result = args->endpoint->BulkTransfer(args->data, args->length);
	return B_OK;
}


// BulkTransfer() with a time limit. The USB Kit has none: the call waits in
// the kernel until the printer answers. So the transfer runs in a thread of
// its own, which is killed when the time is up. usb_raw's wait can be
// interrupted by a kill; it then cancels the transfer itself. The thread is
// waited for before returning, so `data` is not used after that.
static ssize_t
TimedBulkTransfer(const BUSBEndpoint* endpoint, void* data, size_t length,
	bigtime_t timeout)
{
	TransferArgs args = { endpoint, data, length, B_ERROR };
	thread_id thread = spawn_thread(TransferThread, "ipp-usb transfer",
		B_NORMAL_PRIORITY, &args);
	if (thread < 0)
		return thread;
	resume_thread(thread);

	status_t exitValue;
	status_t status = wait_for_thread_etc(thread, B_RELATIVE_TIMEOUT, timeout,
		&exitValue);
	if (status != B_OK) {
		kill_thread(thread);
		wait_for_thread(thread, &exitValue);
		return status == B_WOULD_BLOCK ? B_TIMED_OUT : status;
	}
	return args.result;
}


static ssize_t
SendAll(const BUSBEndpoint* out, const uint8* data, size_t size)
{
	size_t sent = 0;
	while (sent < size) {
		size_t chunk = size - sent;
		if (chunk > kTransferSize)
			chunk = kTransferSize;
		ssize_t n = TimedBulkTransfer(out, (void*)(data + sent), chunk,
			kWriteTimeout);
		if (n < 0)
			return n;
		sent += n;
	}
	return sent;
}


status_t
IPPUSB::Exchange(const char* url, const std::vector<uint8>& request,
	std::vector<uint8>& response, BString& error, bigtime_t timeout)
{
	return Exchange(url, request, NULL, 0, response, error, timeout);
}


status_t
IPPUSB::Exchange(const char* url, const std::vector<uint8>& request,
	std::istream* body, size_t bodyLength, std::vector<uint8>& response,
	BString& error, bigtime_t timeout)
{
	response.clear();

	IPPUSBPrinter printer;
	if (!Find(url, printer)) {
		error = "USB printer not connected";
		return B_ENTRY_NOT_FOUND;
	}

	BUSBDevice device(printer.devicePath.String());
	if (device.InitCheck() != B_OK) {
		error = "Cannot open USB device";
		return B_ERROR;
	}
	const BUSBConfiguration* config = device.ActiveConfiguration();
	if (config == NULL) {
		error = "USB device has no active configuration";
		return B_ERROR;
	}

	// Pick an IPP-USB interface. Prefer one whose default alternate is not
	// a printer class interface: that one is the classic print channel,
	// which Haiku's "USB Port" transport (user space, through the USB Kit
	// like this code) may be using. Haiku has no kernel printer driver.
	const BUSBInterface* chosen = NULL;
	int32 chosenAlternate = -1;
	uint32 count = config->CountInterfaces();
	for (uint32 i = 0; i < count; i++) {
		const BUSBInterface* interface = config->InterfaceAt(i);
		if (interface == NULL)
			continue;
		int32 alternate = FindIPPUSBAlternate(interface);
		if (alternate < 0)
			continue;
		const BUSBInterface* first = interface->AlternateAt(0);
		bool classic = first != NULL && first->Class() == kPrinterClass
			&& first->Protocol() != kIPPUSBProtocol;
		if (chosen == NULL || !classic) {
			chosen = interface;
			chosenAlternate = alternate;
			if (!classic)
				break;
		}
	}
	if (chosen == NULL) {
		error = "No IPP-USB interface";
		return B_ERROR;
	}

	BUSBInterface* interface = const_cast<BUSBInterface*>(chosen);
	if (interface->ActiveAlternateIndex() != (uint32)chosenAlternate) {
		if (interface->SetAlternate(chosenAlternate) != B_OK) {
			error = "Cannot select the IPP-USB interface";
			return B_ERROR;
		}
	}

	const BUSBEndpoint* in = NULL;
	const BUSBEndpoint* out = NULL;
	uint32 endpoints = interface->CountEndpoints();
	for (uint32 i = 0; i < endpoints; i++) {
		const BUSBEndpoint* endpoint = interface->EndpointAt(i);
		if (endpoint == NULL || !endpoint->IsBulk())
			continue;
		if (endpoint->IsInput() && in == NULL)
			in = endpoint;
		if (endpoint->IsOutput() && out == NULL)
			out = endpoint;
	}
	if (in == NULL || out == NULL) {
		error = "IPP-USB interface has no bulk endpoints";
		return B_ERROR;
	}

	// send: the request, then the body piece by piece
	std::vector<uint8> buffer(kTransferSize);
	ssize_t written = request.empty() ? 0
		: SendAll(out, &request[0], request.size());
	if (written < 0) {
		error = written == B_TIMED_OUT
			? "The USB printer does not take data" : "USB write failed";
		return written == B_TIMED_OUT ? B_TIMED_OUT : B_ERROR;
	}
	size_t left = body != NULL ? bodyLength : 0;
	while (left > 0) {
		size_t chunk = left < buffer.size() ? left : buffer.size();
		body->read((char*)&buffer[0], chunk);
		size_t got = body->gcount();
		if (got == 0) {
			error = "Cannot read the print job";
			return B_ERROR;
		}
		written = SendAll(out, &buffer[0], got);
		if (written < 0) {
			error = written == B_TIMED_OUT
				? "The USB printer does not take data" : "USB write failed";
			return written == B_TIMED_OUT ? B_TIMED_OUT : B_ERROR;
		}
		left -= got;
	}

	// receive until the HTTP message is complete
	int emptyReads = 0;
	while (true) {
		ssize_t n = TimedBulkTransfer(in, &buffer[0], buffer.size(), timeout);
		if (n == B_TIMED_OUT) {
			error = "No response from the USB printer";
			return B_TIMED_OUT;
		}
		if (n < 0) {
			error = "USB read failed";
			return B_ERROR;
		}
		if (n == 0) {
			if (++emptyReads > 1000) {
				error = "No response from the USB printer";
				return B_TIMED_OUT;
			}
			snooze(10000);
			continue;
		}
		emptyReads = 0;
		response.insert(response.end(), buffer.begin(), buffer.begin() + n);
		if (CompleteMessageLength(response) > 0)
			break;
		if (response.size() > kMaxResponse) {
			error = "USB response too large";
			return B_ERROR;
		}
	}
	return B_OK;
}
