CXX ?= g++
CPPFLAGS += $(shell pkg-config --cflags gtkmm-3.0)
CXXFLAGS ?= -O2 -g
CXXFLAGS += -std=c++17 -Wall -Wextra -Wpedantic -pthread
LDLIBS += $(shell pkg-config --libs gtkmm-3.0) -pthread

all: build/0hex01-radio-gui

build/0hex01-radio-gui: main.cpp vendor/json.hpp
	mkdir -p build
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) main.cpp -o $@ $(LDLIBS)

install: all
	install -Dm755 build/0hex01-radio-gui $(HOME)/.local/bin/0hex01-radio-gui
	install -Dm644 radio.svg $(HOME)/.local/share/icons/hicolor/scalable/apps/0hex01-radio-gui.svg
	mkdir -p $(HOME)/.local/share/applications
	sed 's|@EXEC@|$(HOME)/.local/bin/0hex01-radio-gui|' 0hex01-radio-gui.desktop > $(HOME)/.local/share/applications/0hex01-radio-gui.desktop

clean:
	rm -rf build

.PHONY: all install clean
