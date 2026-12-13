
LOCAL_PATH := $(call my-dir)

include $(CLEAR_VARS)

LOCAL_SRC_FILES := gps_pc_mode.c fft.c

LOCAL_MODULE := libgpspc

LOCAL_C_INCLUDES := \
	$(LOCAL_PATH)\
	hardware/libhardware_legacy \
	hardware/libhardware_legacy/include/hardware_legacy \
	hardware/libhardware/include/hardware

LOCAL_SHARED_LIBRARIES := \
	libc \
	libutils \
	libcutils \
	liblog \
	libdl

LOCAL_PROPRIETARY_MODULE := true

LOCAL_PRELINK_MODULE := false
ifeq ($(strip $(PLATFORM_VERSION)),7.0)
LOCAL_CFLAGS += -DGNSS_ANDROIDN
endif
LOCAL_CFLAGS += -DGNSS_ANDROIDN #it the test

LOCAL_CFLAGS += -Wno-error=unused-variable -Wno-error=unused-parameter

include $(BUILD_SHARED_LIBRARY)


