BUILD_DIR ?= /tmp/sheng_build_kwin/vk_drm_layer
DESTDIR ?=

CC ?= gcc
CFLAGS := -O2 -Wall -Wextra -Werror -fPIC -fvisibility=hidden -I$(BUILD_DIR)
LDFLAGS := -shared -Wl,-soname,libVkLayer_mojito_drm.so -lpthread -lwayland-client -ldl

DMABUF_XML := /usr/share/wayland-protocols/unstable/linux-dmabuf/linux-dmabuf-unstable-v1.xml
DMABUF_H := $(BUILD_DIR)/linux-dmabuf-unstable-v1-client-protocol.h
DMABUF_C := $(BUILD_DIR)/linux-dmabuf-unstable-v1-protocol.c

TARGET := $(BUILD_DIR)/libVkLayer_mojito_drm.so

.PHONY: all clean install

all: $(TARGET)

$(DMABUF_H): $(DMABUF_XML)
	@mkdir -p $(BUILD_DIR)
	wayland-scanner client-header $< $@

$(DMABUF_C): $(DMABUF_XML)
	@mkdir -p $(BUILD_DIR)
	wayland-scanner private-code $< $@

$(TARGET): mojito_drm_layer.c mojito_wayland_wsi.c mojito_wayland_wsi.h $(DMABUF_H) $(DMABUF_C)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) mojito_drm_layer.c mojito_wayland_wsi.c $(DMABUF_C) -o $@ $(LDFLAGS)

install: $(TARGET)
	install -d $(DESTDIR)/usr/local/lib $(DESTDIR)/etc/vulkan/implicit_layer.d
	install -m 0755 $(TARGET) $(DESTDIR)/usr/local/lib/libVkLayer_mojito_drm.so
	install -m 0644 mojito_drm.json $(DESTDIR)/etc/vulkan/implicit_layer.d/mojito_drm.json

clean:
	rm -rf $(BUILD_DIR)
