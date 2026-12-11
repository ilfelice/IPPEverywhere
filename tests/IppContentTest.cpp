/*
 * SPDX-FileCopyrightText: 2026 R5 Operating System Contributors
 * SPDX-License-Identifier: MIT
 *
 * Checks the IPP response parser (IPPTransport/IppContent.cpp) with
 * well-formed and broken printer replies. Run "make test" in this folder.
 */


#include <sstream>
#include <stdio.h>
#include <string>

#include "IppContent.h"


static int sFailures = 0;


static void
Check(bool condition, const char* what)
{
	printf("%s: %s\n", condition ? "ok  " : "FAIL", what);
	if (!condition)
		sFailures++;
}


// Builds the bytes of an IPP message, as a printer would send them.
class Reply {
public:
	Reply(uint16 status = 0)
	{
		U16(0x0200);		// IPP 2.0
		U16(status);
		U32(1);				// request-id
	}

	Reply& Tag(uint8 tag)
	{
		fBytes += (char)tag;
		return *this;
	}

	Reply& U16(uint16 value)
	{
		fBytes += (char)(value >> 8);
		fBytes += (char)value;
		return *this;
	}

	Reply& U32(uint32 value)
	{
		U16(value >> 16);
		return U16(value & 0xffff);
	}

	Reply& Bytes(const std::string& bytes)
	{
		fBytes += bytes;
		return *this;
	}

	// tag, name, then one value with its length
	Reply& Attribute(uint8 tag, const char* name, const std::string& value)
	{
		Tag(tag);
		U16(std::string(name).size());
		Bytes(name);
		U16(value.size());
		return Bytes(value);
	}

	const std::string& Data() const { return fBytes; }

private:
	std::string	fBytes;
};


static std::string
Int32Bytes(uint32 value)
{
	Reply r;
	r.U32(value);
	return r.Data().substr(8);
}


static std::string
Parse(const std::string& data, bool& streamFailed)
{
	std::istringstream in(data);
	IppContent content;
	in >> content;
	streamFailed = in.fail();
	std::ostringstream out;
	content.print(out);
	return out.str();
}


static bool
Has(const std::string& text, const char* part)
{
	return text.find(part) != std::string::npos;
}


int
main()
{
	bool failed;

	// A well-formed reply. The attribute after the unknown tag 0x60 must
	// still be read.
	{
		Reply r;
		r.Tag(0x04);		// printer attributes
		r.Attribute(0x21, "copies-default", Int32Bytes(3));
		r.Attribute(0x32, "printer-resolution-default",
			Int32Bytes(600) + Int32Bytes(1200) + std::string(1, '\3'));
		r.Attribute(0x33, "copies-supported",
			Int32Bytes(1) + Int32Bytes(99));
		r.Attribute(0x60, "unknown-attribute", "xyz");
		r.Attribute(0x44, "sides-default", "one-sided");
		r.Tag(0x03);		// end of attributes
		std::string text = Parse(r.Data(), failed);
		Check(!failed, "well-formed reply reads without error");
		Check(Has(text, "Value: 3\n"), "integer");
		Check(Has(text, "Value(xres): 600\n")
			&& Has(text, "Value(yres): 1200\n")
			&& Has(text, "Value(unit): 3\n"), "resolution, one 9-byte value");
		Check(Has(text, "Value(lower): 1\n")
			&& Has(text, "Value(upper): 99\n"), "rangeOfInteger, one 8-byte value");
		Check(Has(text, "Value: one-sided\n"),
			"attribute after an unknown tag is read");
	}

	// A length of 0x8000 and up is negative as a short. It must end the
	// reply instead of moving the stream backwards.
	{
		Reply r;
		r.Tag(0x04);
		r.Tag(0x44).U16(4).Bytes("name").U16(0xfff0);
		r.Attribute(0x44, "after", "value");
		r.Tag(0x03);
		std::string text = Parse(r.Data(), failed);
		Check(failed, "negative length stops the reply");
		Check(!Has(text, "after"), "nothing is read after a negative length");
	}

	// A value cut short by the end of the reply.
	{
		Reply r;
		r.Tag(0x04);
		r.Tag(0x44).U16(4).Bytes("name").U16(100).Bytes("short");
		Parse(r.Data(), failed);
		Check(failed, "truncated value fails the stream");
	}

	// A reply with far more attributes than any printer sends.
	{
		Reply r;
		r.Tag(0x04);
		for (int i = 0; i < 5000; i++)
			r.Attribute(0x21, "n", Int32Bytes(i));
		r.Tag(0x03);
		Parse(r.Data(), failed);
		Check(failed, "more than 4096 attributes are refused");
	}

	// What we write, we read back the same.
	{
		IppContent request;
		request.setDelimiter(IPP_PRINTER_ATTRIBUTES_TAG);
		request.setResolution("printer-resolution", 300, 600,
			IPP_DOTS_PER_INCH);
		request.setRangeOfInteger("copies-supported", 2, 7);
		request.setDelimiter(IPP_END_OF_ATTRIBUTES_TAG);
		std::ostringstream out;
		out << request;
		Check((int)out.str().size() == request.length(),
			"length() matches the bytes written");
		std::string text = Parse(out.str(), failed);
		Check(!failed && Has(text, "Value(xres): 300\n")
			&& Has(text, "Value(yres): 600\n")
			&& Has(text, "Value(lower): 2\n")
			&& Has(text, "Value(upper): 7\n"), "resolution and range round trip");
	}

	if (sFailures == 0)
		printf("All tests passed.\n");
	else
		printf("%d test(s) failed.\n", sFailures);
	return sFailures == 0 ? 0 : 1;
}
