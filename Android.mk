LOCAL_PATH := $(call my-dir)
include $(CLEAR_VARS)
LOCAL_MODULE     := carboost_shake
LOCAL_SRC_FILES  := main.cpp include/mod/logger.cpp
LOCAL_C_INCLUDES := $(LOCAL_PATH)/include
LOCAL_LDLIBS     := -llog
include $(BUILD_SHARED_LIBRARY)
