CROSS_COMPILE ?= aarch64-linux-gnu-
ifeq ($(origin CC),default)
CC := $(CROSS_COMPILE)gcc
endif

# Paths to Rockchip MPP staging root (contains include/rockchip & lib/librockchip_mpp.so)
# and RKNN Toolkit2 C API header directory (contains rknn_api.h).
MPP_PREFIX ?= ../syno/build/ffmpeg-spk-work/stage/usr
RKNN_INC   ?= ../syno/build/rknn-sdk/include

MPP_INC ?= $(MPP_PREFIX)/include/rockchip
MPP_LIB ?= $(MPP_PREFIX)/lib

CFLAGS  ?= -O2 -Wall -Wextra
CPPFLAGS += -Isrc -I$(MPP_INC) -I$(RKNN_INC)
LDFLAGS  += -L$(MPP_LIB) -Wl,-rpath,'$$ORIGIN/lib:$$ORIGIN/../lib:/var/packages/RKNPUMotion/target/lib:/usr/local/ss_mpp_motiond/lib:/usr/local/lib'
LDLIBS   += -lrockchip_mpp -lpthread -ldl -lm

TARGET := ss_mpp_motiond
CGI_TARGET := rknpu_api_cgi
SRCS   := \
	src/ss_mpp_motiond.c \
	src/rknn_detector.c \
	src/rk_rga.c \
	src/ss_event_db.c \
	src/ss_native_cfg.c \
	src/ss_reclog.c \
	src/ss_camera.c
OBJS   := $(SRCS:.c=.o)

.PHONY: all clean

all: $(TARGET) $(CGI_TARGET)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS) $(LDLIBS)

$(CGI_TARGET): src/rknpu_api_cgi.c
	$(CC) $(CFLAGS) -o $@ $< -lm

%.o: %.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

clean:
	rm -f $(TARGET) $(CGI_TARGET) $(OBJS)
