# Makefile for mojito-input-mux (Plan D2)
# Build intermediates stay strictly under BUILD_DIR (/tmp/mojito_build_io/input_mux)

CXX ?= g++
CXXFLAGS ?= -O2 -std=c++17 -Wall -Wextra -Werror -D_GNU_SOURCE
LDFLAGS ?=

BUILD_DIR ?= /tmp/mojito_build_io/input_mux
TARGET := $(BUILD_DIR)/mojito-input-mux
OBJS := $(BUILD_DIR)/mojito_input_mux.o

.PHONY: all clean install

all: $(TARGET)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/mojito_input_mux.o: mojito_input_mux.cpp android_pointer.h ../kwin_hwc/mojito_unix_listener.h ../kwin_hwc/mojito_hwc_protocol.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(TARGET): $(OBJS)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

install: $(TARGET)
	install -d /usr/local/bin
	install -m 0755 $(TARGET) /usr/local/bin/mojito-input-mux

clean:
	rm -rf $(BUILD_DIR)
