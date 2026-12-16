CXX      = g++
CXXFLAGS = -std=c++14 -Wall -Werror

all: twmailer-server twmailer-client

twmailer-server: src/server/main.cpp src/common/network.h
	$(CXX) $(CXXFLAGS) -o twmailer-server src/server/main.cpp -lldap -llber
	
twmailer-client: src/client/main.cpp src/common/network.h
	$(CXX) $(CXXFLAGS) -o twmailer-client src/client/main.cpp

clean:
	rm -f twmailer-server twmailer-client

.PHONY: all clean
