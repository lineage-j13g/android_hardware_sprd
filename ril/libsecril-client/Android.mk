# Copyright 2006 The Android Open Source Project

LOCAL_PATH:= $(call my-dir)

include $(CLEAR_VARS)


LOCAL_SRC_FILES:= \
    secril-client.cpp

LOCAL_SHARED_LIBRARIES := \
    libutils \
    libbinder \
    libcutils \
    libhardware_legacy \
    liblog

LOCAL_CFLAGS := 

ifeq ($(TARGET_BOARD_PLATFORM),sc8830 scx15)
LOCAL_CFLAGS += -DRIL_CALL_AUDIO_PATH_EXTRAVOLUME
endif

ifneq ($(filter m7450 mdm9x35 ss333 xmm7260,$(BOARD_MODEM_TYPE)),)
LOCAL_CFLAGS += -DSAMSUNG_NEXT_GEN_MODEM
endif

LOCAL_MODULE:= libsecril-client

# The SPRD/Samsung telephony/ril.h must win over hardware/ril/include,
# which Soong still puts on the global include path.
LOCAL_C_INCLUDES += $(LOCAL_PATH)/../include
LOCAL_EXPORT_C_INCLUDE_DIRS := $(LOCAL_PATH) $(LOCAL_PATH)/../include

LOCAL_PROPRIETARY_MODULE := true

LOCAL_PRELINK_MODULE := false

include $(BUILD_SHARED_LIBRARY)
