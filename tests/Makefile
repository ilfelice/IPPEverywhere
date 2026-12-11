## Builds and runs the IPP parser test: "make test".

CXX ?= g++
CXXFLAGS ?= -O2 -Wall
LIBS = $(if $(filter Haiku,$(shell uname)),-lnetwork)

IppContentTest: IppContentTest.cpp ../IPPTransport/IppContent.cpp ../IPPTransport/IppContent.h
	$(CXX) $(CXXFLAGS) -I../IPPTransport -o $@ IppContentTest.cpp ../IPPTransport/IppContent.cpp $(LIBS)

test: IppContentTest
	./IppContentTest

clean:
	rm -f IppContentTest

.PHONY: test clean
