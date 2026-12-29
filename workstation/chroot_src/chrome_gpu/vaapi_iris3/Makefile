CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra -Wno-unused-parameter -fPIC -fvisibility=hidden -std=gnu11
LDFLAGS ?= -shared -Wl,-soname,msm_drm_drv_video.so
LDLIBS ?= -lpthread -ldl

TARGET = msm_drm_drv_video.so
SRCS = vaapi_driver.c subpicture.c iris3_v4l2.c encode_headers.c vk_blit.c vk_transform.c synth_h264.c synth_hevc.c hevc_entries.c synth_vp9.c synth_av1.c vpp_neon.c
OBJS = $(SRCS:.c=.o)

.PHONY: all clean install

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(LDFLAGS) -o $@ $(OBJS) $(LDLIBS)

transform_spv.h: transform.comp
	glslangValidator -V -Os --vn mojito_transform_spv -o $@.tmp $< && mv $@.tmp $@

vk_transform.o: transform_spv.h vk_transform.h
vk_blit.o: vk_transform.h

%.o: %.c vaapi_driver.h iris3_v4l2.h vidc_sessions.h vidc_output.h vk_blit.h bitstream.h encode_headers.h rgb_layout.h hevc_entries.h
	$(CC) $(CFLAGS) -c -o $@ $<

install: $(TARGET)
	install -m 0755 $(TARGET) /usr/lib/aarch64-linux-gnu/dri/$(TARGET)

clean:
	rm -f $(OBJS) $(TARGET) transform_spv.h transform_spv.h.tmp
