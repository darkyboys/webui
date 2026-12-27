CXX      := g++
PKGCFLAGS := $(shell pkg-config --cflags gtk+-3.0 webkit2gtk-4.1)
PKGLIBS   := $(shell pkg-config --libs gtk+-3.0 webkit2gtk-4.1)
CXXFLAGS := -std=c++17 -Wall -O2 $(PKGCFLAGS)
LDFLAGS  := $(PKGLIBS)

.PHONY: all clean test
all: main

main: main.cc webui.o
	$(CXX) $(CXXFLAGS) main.cc webui.o -o main $(LDFLAGS)

webui.o: webui.hh webui.cc
	$(CXX) $(CXXFLAGS) -c webui.cc -o webui.o

clean:
	rm -rf main webui.o bridge_cookies mini_app_cookies optional stress_cookies

test: main
	./main stress

stress: stress.cc webui.o
	@$(CXX) $(CXXFLAGS) stress.cc webui.o -o stress $(LDFLAGS)
	./stress
	@rm -rf stress