LOCAL_PATH := $(call my-dir)
include $(CLEAR_VARS)

LOCAL_MODULE    := SAMenu
LOCAL_SRC_FILES := main.cpp \
    imgui/imgui.cpp imgui/imgui_draw.cpp imgui/imgui_tables.cpp imgui/imgui_widgets.cpp \
    imgui/backends/imgui_impl_opengl3.cpp
LOCAL_C_INCLUDES := $(LOCAL_PATH) $(LOCAL_PATH)/imgui $(LOCAL_PATH)/imgui/backends $(LOCAL_PATH)/AML
LOCAL_CPPFLAGS  := -std=c++17 -O2 -fexceptions -DIMGUI_IMPL_OPENGL_ES2
LOCAL_LDLIBS    := -llog -ldl -lEGL -lGLESv2
include $(BUILD_SHARED_LIBRARY)

# Application.mk: APP_ABI := armeabi-v7a, APP_STL := c++_static, APP_PLATFORM := android-21
# Folder layout: SAMenu/{main.cpp,Android.mk,imgui/,AML/mod/{amlmod.h,logger.h}}
# Output: libSAMenu.so -> /Android/data/com.rockstargames.gtasa/files/mods/ (AML mods folder)
