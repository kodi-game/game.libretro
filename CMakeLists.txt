cmake_minimum_required(VERSION 3.5...4.0)
project(game.libretro)

list(APPEND CMAKE_MODULE_PATH ${PROJECT_SOURCE_DIR}/cmake)

find_package(Kodi REQUIRED)
find_package(LibretroCommon REQUIRED)
find_package(Rcheevos REQUIRED)
find_package(TinyXML REQUIRED)

add_definitions(${RCHEEVOS_DEFINITIONS})

# Achievement sets arrived in game API 8.5.0 and run-ahead in 8.6.0. Checked
# for rather than required, so the add-on still builds against an older Kodi.
include(CheckCXXSourceCompiles)
set(CMAKE_REQUIRED_INCLUDES ${KODI_INCLUDE_DIR} ${KODI_INCLUDE_DIR}/..)
check_cxx_source_compiles("#include <kodi/c-api/addon-instance/game.h>
int main() { game_rc_achievement_sets sets{}; return static_cast<int>(sets.set_count); }"
                          HAVE_GAME_RC_ACHIEVEMENT_SETS)
check_cxx_source_compiles("#include <kodi/c-api/addon-instance/game.h>
int main() { KodiToAddonFuncTable_Game functions{}; return functions.RunFrameSpeculative != nullptr; }"
                          HAVE_GAME_RUNAHEAD_API)
check_cxx_source_compiles("#include <kodi/c-api/addon-instance/game.h>
int main() { game_motion_event motion{}; return GAME_INPUT_EVENT_MOTION + static_cast<int>(motion.accel_x); }"
                          HAVE_GAME_MOTION_API)
unset(CMAKE_REQUIRED_INCLUDES)
if(HAVE_GAME_RC_ACHIEVEMENT_SETS)
  add_definitions(-DHAVE_GAME_RC_ACHIEVEMENT_SETS)
endif()
if(HAVE_GAME_RUNAHEAD_API)
  add_definitions(-DHAVE_GAME_RUNAHEAD_API)
endif()
if(HAVE_GAME_MOTION_API)
  add_definitions(-DHAVE_GAME_MOTION_API)
endif()

include_directories(${KODI_INCLUDE_DIR}
                    ${KODI_INCLUDE_DIR}/..
                    ${PROJECT_SOURCE_DIR}/src
                    ${LIBRETRO_COMMON_INCLUDE_DIRS}
                    ${TINYXML_INCLUDE_DIRS}
                    ${RCHEEVOS_INCLUDE_DIRS})

list(APPEND DEPLIBS ${TINYXML_LIBRARIES})
list(APPEND DEPLIBS ${RCHEEVOS_LIBRARIES})

if(WIN32)
  find_package(dlfcn-win32 REQUIRED)
  list(APPEND DEPLIBS ${dlfcn-win32_LIBRARIES})
  include_directories(${dlfcn-win32_INCLUDE_DIRS})
endif()

set(LIBRETRO_SOURCES src/client.cpp
                     src/audio/AudioStream.cpp
                     src/audio/AudioTiming.cpp
                     src/audio/microphone/FrontendMicrophone.cpp
                     src/audio/SingleFrameAudio.cpp
                     src/cheevos/Cheevos.cpp
                     src/cheevos/CheevosEnvironment.cpp
                     src/cheevos/CheevosFrontendBridge.cpp
                     src/cheevos/CheevosUtils.cpp
                     src/filesystem/FileMapping.cpp
                     src/filesystem/FilesystemUtils.cpp
                     src/filesystem/FrontendVFS.cpp
                     src/filesystem/MissingFileWatcher.cpp
                     src/filesystem/SystemFiles.cpp
                     src/GameInfoLoader.cpp
                     src/input/ButtonMapper.cpp
                     src/input/ControllerLayout.cpp
                     src/input/ControllerTopology.cpp
                     src/input/DefaultControllerTranslator.cpp
                     src/input/DefaultKeyboardTranslator.cpp
                     src/input/InputManager.cpp
                     src/input/InputTranslator.cpp
                     src/input/LibretroDevice.cpp
                     src/input/LibretroDeviceInput.cpp
                     src/libretro/ClientBridge.cpp
                     src/libretro/FrontendBridge.cpp
                     src/libretro/LibretroDLL.cpp
                     src/libretro/LibretroEnvironment.cpp
                     src/libretro/LibretroResources.cpp
                     src/libretro/LibretroTranslator.cpp
                     src/log/Log.cpp
                     src/log/LogAddon.cpp
                     src/log/LogConsole.cpp
                     src/memory/CheevosMemory.cpp
                     src/memory/LibretroMemory.cpp
                     src/memory/MemoryMap.cpp
                     src/settings/LibretroSetting.cpp
                     src/settings/LibretroSettings.cpp
                     src/settings/Settings.cpp
                     src/settings/SettingsXML.cpp
                     src/utils/Base64.cpp
                     src/utils/Hash.cpp
                     src/utils/Timer.cpp
                     src/video/VideoGeometry.cpp
                     src/video/VideoStream.cpp
                     src/video/VideoTiming.cpp
)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  list(APPEND LIBRETRO_SOURCES src/audio/microphone/AlsaMicrophone.cpp)
else()
  list(APPEND LIBRETRO_SOURCES src/audio/microphone/NullMicrophone.cpp)
endif()

set(LIBRETRO_HEADERS src/GameInfoLoader.h
                     src/audio/AudioStream.h
                     src/audio/AudioTiming.h
                     src/audio/microphone/FrontendMicrophone.h
                     src/audio/microphone/IMicrophone.h
                     src/audio/SingleFrameAudio.h
                     src/input/ButtonMapper.h
                     src/cheevos/Cheevos.h
                     src/cheevos/CheevosUtils.h
                     src/filesystem/FileMapping.h
                     src/filesystem/FilesystemDefines.h
                     src/filesystem/FilesystemUtils.h
                     src/filesystem/FrontendVFS.h
                     src/filesystem/MissingFileWatcher.h
                     src/filesystem/SystemFiles.h
                     src/input/ControllerLayout.h
                     src/input/ControllerTopology.h
                     src/input/DefaultControllerDefines.h
                     src/input/DefaultControllerTranslator.h
                     src/input/DefaultKeyboardDefines.h
                     src/input/DefaultKeyboardTranslator.h
                     src/input/InputDefinitions.h
                     src/input/InputManager.h
                     src/input/InputTranslator.h
                     src/input/InputTypes.h
                     src/input/LibretroDevice.h
                     src/input/LibretroDeviceInput.h
                     src/libretro/ClientBridge.h
                     src/libretro/FrontendBridge.h
                     src/libretro/LibretroDLL.h
                     src/libretro/LibretroEnvironment.h
                     src/libretro/LibretroResources.h
                     src/libretro/LibretroTranslator.h
                     src/log/ILog.h
                     src/log/LogAddon.h
                     src/log/LogConsole.h
                     src/log/Log.h
                     src/memory/CheevosMemory.h
                     src/memory/LibretroMemory.h
                     src/memory/MemoryMap.h
                     src/settings/LibretroSetting.h
                     src/settings/LibretroSettings.h
                     src/settings/Settings.h
                     src/settings/SettingsXML.h
                     src/settings/SettingsTypes.h
                     src/utils/Base64.h
                     src/utils/Hash.h
                     src/utils/Timer.h
                     src/video/VideoGeometry.h
                     src/video/VideoStream.h
                     src/video/VideoTiming.h
)

# Vulkan cores on OpenGL ES, through dma-buf images
list(APPEND LIBRETRO_HEADERS src/video/vulkan/IVulkanBridge.h)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  find_path(VULKAN_INCLUDE_DIR vulkan/vulkan.h)
  find_path(EGL_INCLUDE_DIR EGL/eglext.h)
  find_path(GLES3_INCLUDE_DIR GLES3/gl3.h)
endif()
if(VULKAN_INCLUDE_DIR AND EGL_INCLUDE_DIR AND GLES3_INCLUDE_DIR)
  include_directories(${VULKAN_INCLUDE_DIR} ${EGL_INCLUDE_DIR} ${GLES3_INCLUDE_DIR})
  list(APPEND LIBRETRO_SOURCES src/video/vulkan/VulkanBridge.cpp)
  list(APPEND LIBRETRO_HEADERS src/video/vulkan/VulkanBridge.h)
  message(STATUS "Vulkan bridge: enabled")
else()
  list(APPEND LIBRETRO_SOURCES src/video/vulkan/NullVulkanBridge.cpp)
  message(STATUS "Vulkan bridge: disabled, needs the Vulkan, EGL and GLES 3 headers on Linux")
endif()

build_addon(${PROJECT_NAME} LIBRETRO DEPLIBS)

# RetroAchievements identifies an integration by the client name and version in
# the User-Agent, and gates hardcore on it. That version has to be this add-on's,
# so it is taken from the addon.xml build_addon() has just read rather than asked
# for at runtime, where the answer is whichever game client instance is loaded.
target_compile_definitions(${PROJECT_NAME} PRIVATE GAME_LIBRETRO_VERSION="${LIBRETRO_VERSION}")

if(ENABLE_INTERNAL_LIBRETROCOMMON)
  add_dependencies(${PROJECT_NAME} libretro-common)
endif()
if(ENABLE_INTERNAL_RCHEEVOS)
  add_dependencies(${PROJECT_NAME} rcheevos)
endif()

include(CPack)
