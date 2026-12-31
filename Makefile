CXX ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra
PKGS = gtkmm-3.0

all: build/radio-gui-2.0

build/radio-gui-2.0: main.cpp | build
	$(CXX) $(CXXFLAGS) main.cpp -o $@ `pkg-config --cflags --libs $(PKGS)` -pthread

build:
	mkdir -p build

install: build/radio-gui-2.0
	install -Dm755 build/radio-gui-2.0 ~/.local/bin/radio-gui-2.0

clean:
	rm -rf build

.PHONY: all install clean
