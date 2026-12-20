LOCAL_PATH := $(call my-dir)

include $(CLEAR_VARS)

LOCAL_MODULE     := LivingStreets
LOCAL_SRC_FILES  := main.cpp mod/logger.cpp mod/config.cpp
LOCAL_C_INCLUDES := $(LOCAL_PATH)
LOCAL_LDLIBS     := -llog -ldl
LOCAL_CPPFLAGS   := -std=c++17 -O2

include $(BUILD_SHARED_LIBRARY)
