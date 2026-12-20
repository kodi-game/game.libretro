/*
 *  Copyright (C) 2026 Team Kodi (https://kodi.tv)
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE.md for more information.
 */

#include <kodi/c-api/addon_base.h>
#include <kodi/c-api/addon-instance/game.h>
#include <kodi/c-api/filesystem.h>
#include <kodi/c-api/general.h>
#include <kodi/c-api/network.h>
#include <kodi/versions.h>

#include "ReloadCoreState.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <ftw.h>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

namespace
{
struct StreamState
{
  GAME_STREAM_TYPE type;
  bool resetAttempted{false};
  bool destroyNotified{false};
  bool closing{false};
};

std::map<KODI_GAME_STREAM_HANDLE, StreamState> streams;
// A core may deliver audio from its own thread
std::mutex streamsMutex;
bool slowAudioClose = false;
// What's left to read of the content_info_override scenario's game, which is
// big enough for the system to take its memory back once it's freed
size_t overrideGameLeft = 0;
unsigned videoPackets = 0;
std::vector<GAME_PIXEL_FORMAT> videoFormats;
std::vector<GAME_VIDEO_ROTATION> videoRotations;
std::atomic<unsigned> audioPackets{0};
unsigned hardwarePackets = 0;
unsigned hardwareOpens = 0;
unsigned hardwareStarts = 0;
unsigned hardwareCloses = 0;
unsigned framebufferQueries = 0;
bool geometryGrowth = false;
std::vector<std::pair<unsigned, unsigned>> framebufferSizes;
bool failOpen = false;
bool failStart = false;
bool failFramebuffer = false;
bool zeroFramebuffer = false;
bool contextCurrent = false;
AddonInstance_Game* currentGame = nullptr;
enum class HardwareBackend { OpenGL, OpenGLES, None };
HardwareBackend backend = HardwareBackend::OpenGL;
game_hw_rendering_properties negotiated{};
bool hardwareRefused = false;
unsigned negotiations = 0;
// game.libretro's own settings, which Kodi never hands a core
std::string addonSettingsFile;
std::vector<std::string> logLines;
// The settings_file scenario: whether the core's add-on has a settings file,
// and how many options were looked up in it
bool coreSettingsFile = false;
unsigned settingLookups = 0;
unsigned gameCloses = 0;
unsigned notifications = 0;

void Require(bool condition, const char* message)
{
  if (!condition)
  {
    std::fprintf(stderr, "FAIL: %s\n", message);
    // A check can fail on a core's own thread, where exit() would wait on the others
    std::fflush(nullptr);
    std::_Exit(EXIT_FAILURE);
  }
}

KODI_GAME_STREAM_HANDLE OpenStream(KODI_HANDLE, const game_stream_properties* properties)
{
  std::lock_guard<std::mutex> lock(streamsMutex);
  if (properties->type == GAME_STREAM_VIDEO)
    videoFormats.push_back(properties->video.format);
  if (properties->type == GAME_STREAM_HW_FRAMEBUFFER)
  {
    Require(negotiated.context_type != GAME_HW_CONTEXT_NONE,
            "hardware stream opened without an accepted context");
    ++hardwareOpens;
    Require(properties->hw_framebuffer.max_width == 320 &&
                properties->hw_framebuffer.max_height == 240,
            "incorrect hardware allocation geometry");
    Require(properties->hw_framebuffer.nominal_display_aspect_ratio == 16.0f / 9.0f,
            "nominal hardware display aspect ratio lost");
    if (failOpen)
      return nullptr;
  }
  auto* handle = new int;
  streams.emplace(handle, StreamState{properties->type});
  if (properties->type == GAME_STREAM_VIDEO || properties->type == GAME_STREAM_SW_FRAMEBUFFER)
    hardwareRefused = false;
  return handle;
}

bool EnableHardwareRendering(KODI_HANDLE, const game_hw_rendering_properties* properties)
{
  ++negotiations;
  for (const auto& stream : streams)
  {
    if (stream.second.type == GAME_STREAM_HW_FRAMEBUFFER)
      return false;
  }
  negotiated = {};
  hardwareRefused = false;
  if (properties->context_type == GAME_HW_CONTEXT_NONE)
    return false;
  const bool supported =
      (backend == HardwareBackend::OpenGL &&
       (properties->context_type == GAME_HW_CONTEXT_OPENGL ||
        properties->context_type == GAME_HW_CONTEXT_OPENGL_CORE)) ||
      (backend == HardwareBackend::OpenGLES &&
       (properties->context_type == GAME_HW_CONTEXT_OPENGLES2 ||
        properties->context_type == GAME_HW_CONTEXT_OPENGLES3 ||
        properties->context_type == GAME_HW_CONTEXT_OPENGLES_VERSION));
  if (!supported || (properties->context_type == GAME_HW_CONTEXT_OPENGL_CORE &&
                     properties->version_major == 0))
  {
    hardwareRefused = true;
    return false;
  }
  negotiated = *properties;
  return true;
}

void DestroyHardwareContext(KODI_GAME_STREAM_HANDLE handle)
{
  auto& stream = streams.at(handle);
  if (stream.type != GAME_STREAM_HW_FRAMEBUFFER || !stream.resetAttempted || stream.destroyNotified)
    return;

  stream.destroyNotified = true;
  const bool previousContext = contextCurrent;
  contextCurrent = true;
  Require(currentGame->toAddon->HwContextDestroy(currentGame) == GAME_ERROR_NO_ERROR,
          "hardware context destroy failed");
  contextCurrent = previousContext;
}

void DestroyHardwareContexts()
{
  for (const auto& stream : streams)
    DestroyHardwareContext(stream.first);
}

void CloseStream(KODI_HANDLE, KODI_GAME_STREAM_HANDLE handle)
{
  if (slowAudioClose)
  {
    {
      std::lock_guard<std::mutex> lock(streamsMutex);
      streams.at(handle).closing = true;
    }
    // Long enough for a core's audio thread to reach the stream while it closes
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  std::lock_guard<std::mutex> lock(streamsMutex);
  if (streams.at(handle).type == GAME_STREAM_HW_FRAMEBUFFER)
    ++hardwareCloses;
  DestroyHardwareContext(handle);
  Require(streams.erase(handle) == 1, "closing an unknown stream");
  delete static_cast<int*>(handle);
}

bool StartStream(KODI_HANDLE, KODI_GAME_STREAM_HANDLE handle)
{
  Require(streams.at(handle).type == GAME_STREAM_HW_FRAMEBUFFER, "starting an invalid hardware stream");
  streams.at(handle).resetAttempted = true;
  ++hardwareStarts;
  contextCurrent = true;
  const auto result = currentGame->toAddon->HwContextReset(currentGame);
  contextCurrent = false;
  return result == GAME_ERROR_NO_ERROR && !failStart;
}

bool GetStreamBuffer(KODI_HANDLE, KODI_GAME_STREAM_HANDLE handle,
                     unsigned width, unsigned height, game_stream_buffer* buffer)
{
  Require(streams.at(handle).type == GAME_STREAM_HW_FRAMEBUFFER, "framebuffer requested without handle");
  Require(contextCurrent, "framebuffer requested without current context");
  if (!geometryGrowth)
    Require(width == 320 && height == 240, "incorrect framebuffer request geometry");
  framebufferSizes.emplace_back(width, height);
  Require(buffer->type == GAME_STREAM_HW_FRAMEBUFFER, "incorrect framebuffer request type");
  ++framebufferQueries;
  if (failFramebuffer)
    return false;
  buffer->hw_framebuffer.framebuffer = zeroFramebuffer ? 0 : 42;
  return true;
}

void AddStreamData(KODI_HANDLE, KODI_GAME_STREAM_HANDLE handle, const game_stream_packet* packet)
{
  std::lock_guard<std::mutex> lock(streamsMutex);
  Require(streams.count(handle) == 1, "packet sent to a closed stream");
  Require(!streams.at(handle).closing, "packet sent to a stream while it was closing");
  Require(streams.at(handle).type == packet->type, "packet type differs from stream type");
  if (packet->type == GAME_STREAM_VIDEO)
  {
    static const uint16_t expected[] = {0x7c00, 0x03e0, 0x001f, 0x7fff};
    Require(packet->video.width == 2 && packet->video.height == 2, "incorrect frame geometry");
    Require(packet->video.size == sizeof(expected), "incorrect video packet size");
    Require(std::memcmp(packet->video.data, expected, sizeof(expected)) == 0, "incorrect pixels");
    videoRotations.push_back(packet->video.rotation);
    ++videoPackets;
  }
  else if (packet->type == GAME_STREAM_AUDIO)
  {
    static const int16_t expected[] = {100, -100, 200, -200};
    Require(packet->audio.size == sizeof(expected), "incorrect audio packet size");
    Require(std::memcmp(packet->audio.data, expected, sizeof(expected)) == 0, "incorrect samples");
    ++audioPackets;
  }
  else if (packet->type == GAME_STREAM_HW_FRAMEBUFFER)
  {
    Require(packet->hw_framebuffer.framebuffer == 42, "incorrect submitted framebuffer");
    Require(packet->hw_framebuffer.width == 320 && packet->hw_framebuffer.height == 240,
            "incorrect hardware frame dimensions");
    Require(packet->hw_framebuffer.display_aspect_ratio == (hardwarePackets % 2 ? 0.0f : 1.5f),
            "current hardware display aspect ratio lost");
    const GAME_VIDEO_ROTATION rotations[] = {
        GAME_VIDEO_ROTATION_0, GAME_VIDEO_ROTATION_90_CCW,
        GAME_VIDEO_ROTATION_180_CCW, GAME_VIDEO_ROTATION_270_CCW};
    Require(packet->hw_framebuffer.rotation == rotations[hardwarePackets % 4],
            "current hardware rotation lost");
    ++hardwarePackets;
  }
  else
    Require(false, "unexpected stream type");
}
}

// The vfs_v5 scenario's stand-in for Kodi's filesystem: real files under vfsRoot
std::string vfsRoot;

bool UnderVfsRoot(const char* path)
{
  return !vfsRoot.empty() && std::strncmp(path, vfsRoot.c_str(), vfsRoot.size()) == 0;
}

bool VfsStat(void*, const char* path, STAT_STRUCTURE* buffer)
{
  struct stat info{};
  if (::stat(path, &info) != 0)
    return false;
  *buffer = STAT_STRUCTURE{};
  buffer->size = static_cast<uint64_t>(info.st_size);
  buffer->modificationTime = info.st_mtime;
  buffer->isDirectory = S_ISDIR(info.st_mode);
  buffer->isRegular = S_ISREG(info.st_mode);
  buffer->isCharacter = S_ISCHR(info.st_mode);
  return true;
}

// Either slash separates folders, as in Kodi's paths on Windows
std::string LocalPath(std::string path)
{
  std::replace(path.begin(), path.end(), '\\', '/');
  return path;
}

bool VfsDirectoryExists(void*, const char* path)
{
  // Outside the test folder, answer as the other scenarios do
  if (!UnderVfsRoot(path))
    return true;
  struct stat info{};
  return ::stat(LocalPath(path).c_str(), &info) == 0 && S_ISDIR(info.st_mode);
}

bool VfsGetDirectory(void*, const char* path, const char*, VFSDirEntry** items, unsigned int* count)
{
  const std::string folder = LocalPath(path);
  DIR* directory = opendir(folder.c_str());
  if (directory == nullptr)
    return false;
  std::vector<VFSDirEntry> entries;
  while (const dirent* entry = readdir(directory))
  {
    if (std::strcmp(entry->d_name, ".") == 0 || std::strcmp(entry->d_name, "..") == 0)
      continue;
    const std::string full = folder + "/" + entry->d_name;
    struct stat info{};
    if (::stat(full.c_str(), &info) != 0)
      continue;
    VFSDirEntry item{};
    item.label = strdup(entry->d_name);
    item.title = strdup("");
    item.path = strdup(full.c_str());
    item.folder = S_ISDIR(info.st_mode);
    item.size = item.folder ? 0 : static_cast<uint64_t>(info.st_size);
    item.date_time = info.st_mtime;
    entries.push_back(item);
  }
  closedir(directory);
  *count = static_cast<unsigned int>(entries.size());
  *items = new VFSDirEntry[entries.size()];
  std::copy(entries.begin(), entries.end(), *items);
  return true;
}

void VfsFreeDirectory(void*, VFSDirEntry* items, unsigned int count)
{
  for (unsigned int i = 0; i < count; ++i)
  {
    std::free(items[i].label);
    std::free(items[i].title);
    std::free(items[i].path);
  }
  delete[] items;
}

void* VfsOpenForWrite(void*, const char* path, bool overwrite)
{
  struct stat info{};
  if (!overwrite && ::stat(path, &info) == 0)
    return nullptr;
  return std::fopen(path, "wb");
}

std::vector<char> ReadWholeFile(const std::string& path)
{
  std::vector<char> contents;
  if (std::FILE* file = std::fopen(path.c_str(), "rb"))
  {
    char buffer[4096];
    size_t bytes;
    while ((bytes = std::fread(buffer, 1, sizeof(buffer), file)) > 0)
      contents.insert(contents.end(), buffer, buffer + bytes);
    std::fclose(file);
  }
  return contents;
}

// The add-on version Kodi reports, which the system files scenarios update
std::string addonVersion = "test";

std::string ReadText(const std::string& path)
{
  const std::vector<char> contents = ReadWholeFile(path);
  return std::string(contents.begin(), contents.end());
}

void WriteText(const std::string& path, const std::string& text)
{
  for (size_t separator = path.find('/', 1); separator != std::string::npos;
       separator = path.find('/', separator + 1))
    ::mkdir(path.substr(0, separator).c_str(), 0755);
  std::FILE* file = std::fopen(path.c_str(), "wb");
  Require(file != nullptr, "a test file must be writable");
  std::fputs(text.c_str(), file);
  std::fclose(file);
}

bool CopyWholeFile(const char* source, const char* destination)
{
  std::FILE* in = std::fopen(source, "rb");
  if (in == nullptr)
    return false;
  std::FILE* out = std::fopen(destination, "wb");
  if (out == nullptr)
  {
    std::fclose(in);
    return false;
  }
  char buffer[4096];
  size_t bytes;
  bool written = true;
  while (written && (bytes = std::fread(buffer, 1, sizeof(buffer), in)) > 0)
    written = std::fwrite(buffer, 1, bytes, out) == bytes;
  std::fclose(in);
  return std::fclose(out) == 0 && written;
}

void RemoveTree(const std::string& path)
{
  const auto remove = [](const char* item, const struct stat*, int, FTW*)
  { return std::remove(item); };
  nftw(path.c_str(), remove, 16, FTW_DEPTH | FTW_PHYS);
}

int main(int argc, char** argv)
{
  Require(argc == 3 || argc == 4,
          "usage: test_reload <wrapper library> <fixture core library> [scenario]");
  const char* scenario = argc == 4 ? argv[3] : "software";
  const bool testSettings = std::strcmp(scenario, "settings_core_switch") == 0;
  const bool testSettingsFile = std::strcmp(scenario, "settings_file") == 0;
  const bool testVideo = std::strcmp(scenario, "video_core_switch") == 0;
  const bool testCropOverscan = std::strcmp(scenario, "crop_overscan") == 0;
  const bool testSharedSystem = std::strncmp(scenario, "shared_system_", 14) == 0;
  // The shared folder as it is set, and as a core should be given it
  std::string sharedSystemSet = "/shared/system/";
  std::string sharedSystemExpected = "/shared/system";
  if (std::strcmp(scenario, "shared_system_root") == 0)
    sharedSystemSet = sharedSystemExpected = "/";
  else if (std::strcmp(scenario, "shared_system_drive_root") == 0)
    sharedSystemSet = sharedSystemExpected = "D:\\";
  // Real folders: an emulator's resources, its profile and the shared folder
  const bool testSharedFiles = std::strcmp(scenario, "shared_system_files") == 0;
  const bool testOwnFiles = std::strcmp(scenario, "own_system_files") == 0;
  const bool testNoFiles = std::strcmp(scenario, "no_system_files") == 0;
  const bool testSystemFiles = testSharedFiles || testOwnFiles || testNoFiles;
  const bool testPadMouse = std::strcmp(scenario, "pad_is_no_mouse") == 0;
  std::string sharedRoot;
  if (testSystemFiles || testPadMouse)
  {
    char folder[] = "/tmp/game-libretro-shared-XXXXXX";
    Require(mkdtemp(folder) != nullptr, "test folder must be creatable");
    sharedRoot = folder;
    sharedSystemSet = sharedRoot + "/shared/";
    sharedSystemExpected = sharedRoot + "/shared";
  }
  const bool testHardware = std::strcmp(scenario, "hardware") == 0;
  const bool testPreference = std::strncmp(scenario, "preferred_", 10) == 0;
  const bool testHandoff = std::strcmp(scenario, "retained_hardware_software") == 0;
  const bool testGrowth = std::strcmp(scenario, "hardware_geometry_growth") == 0;
  const bool testFailedLoad = std::strncmp(scenario, "failed_load_", 12) == 0;
  const bool testMemoryMap = std::strncmp(scenario, "memory_map_", 11) == 0;
  const bool memoryRetry = std::strcmp(scenario, "failed_load_memory_retry") == 0;
  const bool testContentOverride = std::strcmp(scenario, "content_info_override") == 0;
  const bool standaloneFailure = std::strcmp(scenario, "failed_load_standalone") == 0;
  const bool testCoreName = std::strncmp(scenario, "core_name", 9) == 0;
  // Kodi has passed the core's name since game API 8.2.1
  const bool olderKodi = std::strcmp(scenario, "core_name_older_kodi") == 0;
  const bool testUnnamedHardcore = std::strcmp(scenario, "hardcore_unnamed_core") == 0;
  const bool testHardcoreNextCore = std::strcmp(scenario, "hardcore_next_core") == 0;
  const bool testLateCallbacks = std::strcmp(scenario, "callbacks_after_destroy") == 0;
  const bool testAudioThread = std::strcmp(scenario, "audio_core_thread") == 0;
  const bool testAudioCallback = std::strcmp(scenario, "audio_callback") == 0;
  const bool testAudioCallbackAtStart = std::strcmp(scenario, "audio_callback_at_start") == 0;
  const bool testVfs = std::strcmp(scenario, "vfs_v5") == 0;
  const bool testKeptGameInfo = std::strcmp(scenario, "reset_keeps_game_info") == 0;
  const bool testShutdown = std::strcmp(scenario, "speculative_shutdown") == 0;
  const bool testMessage = std::strcmp(scenario, "speculative_message") == 0;
  // An add-on built for run-ahead, loaded by a Kodi from before it
  const bool olderGameApi = std::strcmp(scenario, "speculative_older_kodi") == 0;
  if (std::strcmp(scenario, "preferred_gles") == 0)
    backend = HardwareBackend::OpenGLES;
  else if (std::strcmp(scenario, "preferred_none") == 0)
    backend = HardwareBackend::None;
  void* coreLibrary = dlopen(argv[2], RTLD_NOW | RTLD_LOCAL);
  Require(coreLibrary != nullptr, "fixture core must load");
  const auto getCoreState = reinterpret_cast<ReloadCoreState* (*)()>(
      dlsym(coreLibrary, "test_core_state"));
  Require(getCoreState != nullptr, "fixture state unavailable");
  const auto environment = reinterpret_cast<bool (*)(unsigned, void*)>(
      dlsym(coreLibrary, "test_core_environment"));
  Require(environment != nullptr, "fixture environment unavailable");
  const auto video = reinterpret_cast<void (*)(const void*, unsigned, unsigned, size_t)>(
      dlsym(coreLibrary, "test_core_video"));
  Require(video != nullptr, "fixture video unavailable");
  ReloadCoreState& core = *getCoreState();
  core.memoryMaps = testMemoryMap;
  core.memoryLoad = memoryRetry || testKeptGameInfo;
  core.contentOverride = testContentOverride;
  core.keepGameInfo = testKeptGameInfo;
  core.hardware = testHardware || testGrowth;
  core.growGeometry = testGrowth;
  geometryGrowth = testGrowth;
  core.audioThread = testAudioThread;
  core.audioCallback = testAudioCallback;
  core.audioCallbackAtStart = testAudioCallbackAtStart;
  // RetroAchievements has hardcore rules for this emulator's options
  if (testHardcoreNextCore)
    core.libraryName = "Snes9x";
  slowAudioClose = testAudioThread;
  void* library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
  if (!library)
  {
    std::fprintf(stderr, "%s\n", dlerror());
    return EXIT_FAILURE;
  }
  const auto create = reinterpret_cast<ADDON_STATUS (*)(KODI_HANDLE)>(dlsym(library, "ADDON_Create"));
  Require(create != nullptr, "wrapper must export ADDON_Create");

  AddonToKodiFuncTable_kodi_addon addonCallbacks{};
  addonCallbacks.get_addon_info = [](KODI_ADDON_BACKEND_HDL, const char*)
  { return strdup(addonVersion.c_str()); };
  addonCallbacks.get_addon_path = [](KODI_ADDON_BACKEND_HDL) { return strdup("/test-core"); };
  AddonToKodiFuncTable_kodi_filesystem filesystemCallbacks{};
  filesystemCallbacks.directory_exists = [](void*, const char*) { return true; };
  filesystemCallbacks.file_exists = [](void*, const char*, bool) { return false; };
  filesystemCallbacks.stat_file = [](void*, const char*, STAT_STRUCTURE*) { return false; };
  filesystemCallbacks.translate_special_protocol = [](void*, const char* path)
  { return strdup(path); };
  if (testSettings)
  {
    addonCallbacks.get_setting_string = [](KODI_ADDON_BACKEND_HDL, const char*, char**)
    { return false; };
  }
  if (testSettingsFile)
  {
    filesystemCallbacks.file_exists = [](void*, const char* path, bool)
    { return coreSettingsFile && std::strcmp(path, "/test-core/resources/settings.xml") == 0; };
    // Kodi holds the value that isn't each option's default
    addonCallbacks.get_setting_string = [](KODI_ADDON_BACKEND_HDL, const char* id, char** value)
    {
      ++settingLookups;
      *value = strdup(std::strcmp(id, "core_v2_option") == 0 ? "first" : "second");
      return true;
    };
  }
  if (testCropOverscan || testSharedSystem)
  {
    addonSettingsFile = std::string(scenario) + "_settings.xml";
    std::FILE* file = std::fopen(addonSettingsFile.c_str(), "w");
    Require(file != nullptr, "settings file must be writable");
    const std::string contents =
        testCropOverscan
            ? "<settings version=\"2\"><setting id=\"cropoverscan\">true</setting></settings>"
            : "<settings version=\"2\"><setting id=\"sharesystemdirectory\">true</setting>"
              "<setting id=\"sharedsystemdirectory\">" +
                  sharedSystemSet + "</setting></settings>";
    std::fputs(contents.c_str(), file);
    std::fclose(file);
    filesystemCallbacks.translate_special_protocol = [](void*, const char* path)
    {
      return strdup(std::strstr(path, "game.libretro/settings.xml") != nullptr
                        ? addonSettingsFile.c_str()
                        : path);
    };
  }
  if (testContentOverride)
  {
    filesystemCallbacks.file_exists = [](void*, const char*, bool) { return true; };
    filesystemCallbacks.open_file = [](void*, const char*, unsigned int) -> void*
    {
      overrideGameLeft = 1024 * 1024;
      return new int;
    };
    filesystemCallbacks.read_file = [](void*, void*, void* buffer, size_t size) -> ssize_t
    {
      const size_t bytes = std::min(size, overrideGameLeft);
      std::memset(buffer, 0x5a, bytes);
      overrideGameLeft -= bytes;
      return static_cast<ssize_t>(bytes);
    };
    filesystemCallbacks.close_file = [](void*, void* file) { delete static_cast<int*>(file); };
  }
  if (memoryRetry || testKeptGameInfo)
  {
    filesystemCallbacks.file_exists = [](void*, const char*, bool) { return true; };
    filesystemCallbacks.open_file = [](void*, const char*, unsigned int) -> void*
    { return new int; };
    filesystemCallbacks.read_file = [](void*, void*, void* buffer, size_t) -> ssize_t
    { *static_cast<char*>(buffer) = 0; return 1; };
    filesystemCallbacks.close_file = [](void*, void* file) { delete static_cast<int*>(file); };
  }
  if (testVfs || testSystemFiles)
  {
    if (testVfs)
    {
      char folder[] = "/tmp/game-libretro-vfs-XXXXXX";
      Require(mkdtemp(folder) != nullptr, "test folder must be creatable");
      vfsRoot = folder;
    }
    else
      vfsRoot = sharedRoot;
    filesystemCallbacks.stat_file = VfsStat;
    filesystemCallbacks.directory_exists = VfsDirectoryExists;
    filesystemCallbacks.create_directory = [](void*, const char* path)
    { return ::mkdir(path, 0755) == 0; };
    filesystemCallbacks.delete_file = [](void*, const char* path) { return std::remove(path) == 0; };
    filesystemCallbacks.get_directory = VfsGetDirectory;
    filesystemCallbacks.free_directory = VfsFreeDirectory;
    // A file that can be found but not read, as one without read permission
    filesystemCallbacks.open_file = [](void*, const char* path, unsigned int) -> void*
    { return std::strstr(path, "unreadable") != nullptr ? nullptr : std::fopen(path, "rb"); };
    filesystemCallbacks.open_file_for_write = VfsOpenForWrite;
    filesystemCallbacks.read_file = [](void*, void* file, void* buffer, size_t size) -> ssize_t
    { return static_cast<ssize_t>(std::fread(buffer, 1, size, static_cast<std::FILE*>(file))); };
    filesystemCallbacks.write_file = [](void*, void* file, const void* buffer, size_t size) -> ssize_t
    { return static_cast<ssize_t>(std::fwrite(buffer, 1, size, static_cast<std::FILE*>(file))); };
    filesystemCallbacks.close_file = [](void*, void* file) { std::fclose(static_cast<std::FILE*>(file)); };
  }
  if (testSystemFiles)
  {
    filesystemCallbacks.file_exists = [](void*, const char* path, bool)
    {
      struct stat info{};
      return UnderVfsRoot(path) && ::stat(path, &info) == 0 && S_ISREG(info.st_mode);
    };
    filesystemCallbacks.copy_file = [](void*, const char* source, const char* destination)
    { return CopyWholeFile(source, destination); };
    filesystemCallbacks.rename_file = [](void*, const char* from, const char* to)
    { return std::rename(from, to) == 0; };
  }
  if (testPadMouse)
  {
    filesystemCallbacks.directory_exists = [](void*, const char*) { return false; };
    filesystemCallbacks.create_directory = [](void*, const char*) { return true; };
    filesystemCallbacks.file_exists = [](void*, const char* path, bool)
    { return ::access(path, F_OK) == 0; };
  }
  AddonToKodiFuncTable_kodi_network networkCallbacks{};
  networkCallbacks.get_user_agent = [](void*) { return strdup("reload-test"); };
  AddonToKodiFuncTable_Addon callbacks{};
  callbacks.free_string = [](KODI_ADDON_BACKEND_HDL, char* value) { std::free(value); };
  callbacks.addon_log_msg = [](KODI_ADDON_BACKEND_HDL, int, const char* message)
  { logLines.emplace_back(message); };
  callbacks.kodi_addon = &addonCallbacks;
  callbacks.kodi_filesystem = &filesystemCallbacks;
  callbacks.kodi_network = &networkCallbacks;
  AddonToKodiFuncTable_kodi kodiCallbacks{};
  kodiCallbacks.queue_notification = [](void*, int, const char*, const char*, const char*,
                                        unsigned int, bool, unsigned int)
  {
    ++notifications;
    return true;
  };
  callbacks.kodi = &kodiCallbacks;

  AddonProps_Game properties{};
  properties.supports_vfs = memoryRetry || testKeptGameInfo;
  properties.game_client_dll_path = argv[2];
  properties.profile_directory = "/unused-reload-test";
  // Kodi lists a game resource add-on's folder before the emulator's own
  const std::string userResources = sharedRoot + "/user/resources";
  const std::string addonResources = sharedRoot + "/addon/resources";
  const std::string profile = sharedRoot + "/profile";
  const std::string shared = sharedRoot + "/shared/";
  // Kodi creates the emulator's own resource folder in its profile, and lists it
  // once there's something in it, joined with a backslash on Windows
  const std::string ownResources = profile + "/resources";
  const std::string ownResourcesListed = profile + "\\resources";
  const std::string own = ownResources + "/system";
  const char* resourceDirectories[] = {userResources.c_str(), addonResources.c_str()};
  const char* sharedResourceDirectories[] = {userResources.c_str(), ownResources.c_str(),
                                             addonResources.c_str()};
  const char* ownResourceDirectories[] = {ownResourcesListed.c_str(), addonResources.c_str()};
  if (testSystemFiles)
  {
    properties.resource_directories = resourceDirectories;
    properties.resource_directory_count = 2;
    properties.profile_directory = profile.c_str();
    ::mkdir(profile.c_str(), 0755);
    ::mkdir(ownResources.c_str(), 0755);
    if (!testNoFiles)
    {
      WriteText(addonResources + "/system/bios.bin", "shipped bios");
      WriteText(addonResources + "/system/core/data.txt", "v1");
    }
  }
  if (testSharedFiles)
  {
    WriteText(userResources + "/system/bios.bin", "resource bios");
    WriteText(addonResources + "/system/mine.txt", "shipped");
    WriteText(shared + "mine.txt", "already there");
    WriteText(addonResources + "/system/same.txt", "same");
    WriteText(shared + "same.txt", "same");
    WriteText(shared + "other.bin", "someone else's");
    // An older dump left in the emulator's own folder from before sharing
    properties.resource_directories = sharedResourceDirectories;
    properties.resource_directory_count = 3;
    WriteText(own + "/IPL.bin", "old dump");
    WriteText(shared + "IPL.bin", "newer dump");
  }
  if (testOwnFiles || testNoFiles)
  {
    // The own folder is empty, so Kodi lists only the folder the emulator is
    // installed in
    properties.resource_directories = resourceDirectories + 1;
    properties.resource_directory_count = 1;
  }
  if (testPadMouse)
  {
    properties.resource_directories = resourceDirectories + 1;
    properties.resource_directory_count = 1;
    WriteText(addonResources + "/buttonmap.xml",
              "<buttonmap version=\"2\">"
              "<controller id=\"pad\" type=\"RETRO_DEVICE_JOYPAD\">"
              "<feature name=\"start\" mapto=\"RETRO_DEVICE_ID_JOYPAD_START\"/></controller>"
              "<controller id=\"mouse\" type=\"RETRO_DEVICE_MOUSE\">"
              "<feature name=\"right\" mapto=\"RETRO_DEVICE_ID_MOUSE_RIGHT\"/>"
              "<feature name=\"button4\" mapto=\"RETRO_DEVICE_ID_MOUSE_BUTTON_4\"/></controller>"
              "</buttonmap>");
    WriteText(addonResources + "/topology.xml",
              "<logicaltopology><port type=\"controller\" id=\"1\">"
              "<accepts controller=\"pad\"/><accepts controller=\"mouse\"/>"
              "</port><port type=\"mouse\"><accepts controller=\"mouse\"/></port>"
              "</logicaltopology>");
  }
  if (testCoreName || testHardcoreNextCore)
    properties.libretro_core = "reload_libretro";
  AddonToKodiFuncTable_Game gameCallbacks{};
  gameCallbacks.OpenStream = OpenStream;
  gameCallbacks.CloseStream = CloseStream;
  gameCallbacks.AddStreamData = AddStreamData;
  gameCallbacks.EnableHardwareRendering = EnableHardwareRendering;
  gameCallbacks.SetGameTiming = [](KODI_HANDLE, const game_system_timing* timing)
  {
    Require(timing->fps == 70.0 && timing->sample_rate == 48000.0,
            "SET_SYSTEM_AV_INFO lost timing");
  };
  gameCallbacks.StartStream = StartStream;
  gameCallbacks.CloseGame = [](KODI_HANDLE) { ++gameCloses; };
  gameCallbacks.GetStreamBuffer = GetStreamBuffer;
  gameCallbacks.ReleaseStreamBuffer = [](KODI_HANDLE, KODI_GAME_STREAM_HANDLE handle,
                                        game_stream_buffer* buffer)
  {
    Require(streams.count(handle) == 1, "released framebuffer after stream closed");
    Require(buffer->hw_framebuffer.framebuffer == 42, "released an invalid framebuffer");
  };
  KodiToAddonFuncTable_Game gameFunctions{};
  AddonInstance_Game game{&properties, &gameCallbacks, &gameFunctions};
  currentGame = &game;
  KODI_ADDON_INSTANCE_INFO info{};
  info.type = ADDON_INSTANCE_GAME;
  info.version = olderKodi ? "8.2.0" : olderGameApi ? "8.5.0" : ADDON_INSTANCE_VERSION_GAME;
  KODI_ADDON_INSTANCE_FUNC instanceFunctions{};
  KODI_ADDON_INSTANCE_STRUCT instance{};
  instance.info = &info;
  instance.functions = &instanceFunctions;
  instance.game = &game;
  KodiToAddonFuncTable_Addon functions{};
  AddonGlobalInterface interface{};
  interface.firstKodiInstance = &instance;
  interface.toKodi = &callbacks;
  interface.toAddon = &functions;
  const ADDON_STATUS status = create(&interface);
  Require(status == ADDON_STATUS_OK || status == ADDON_STATUS_NEED_SETTINGS, "addon creation failed");

  if (testCropOverscan)
  {
    bool overscan = true;
    const bool answered = environment(RETRO_ENVIRONMENT_GET_OVERSCAN, &overscan);
    std::remove(addonSettingsFile.c_str());
    Require(answered && !overscan, "game.libretro's crop overscan setting must reach the core");
  }
  if (testSharedSystem)
  {
    const char* directory = nullptr;
    const bool answered = environment(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &directory);
    if (!testSharedFiles)
      std::remove(addonSettingsFile.c_str());
    Require(answered && directory != nullptr && directory == sharedSystemExpected,
            "every emulator must be given the shared system folder");
  }
  const auto recreate = [&]()
  {
    functions.destroy(interface.addonBase);
    interface.addonBase = nullptr;
    interface.globalSingleInstance = nullptr;
    const ADDON_STATUS nextStatus = create(&interface);
    Require(nextStatus == ADDON_STATUS_OK || nextStatus == ADDON_STATUS_NEED_SETTINGS,
            "emulator creation failed");
  };
  const auto systemDirectory = [&]()
  {
    const char* directory = nullptr;
    return environment(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &directory) && directory != nullptr
               ? std::string(directory)
               : std::string();
  };
  if (testSharedFiles)
  {
    Require(ReadText(shared + "core/data.txt") == "v1",
            "an emulator's system file must be copied into the shared folder");
    Require(ReadText(shared + "bios.bin") == "resource bios",
            "the resource folder listed first must give the copy");
    Require(ReadText(shared + "mine.txt") == "shipped",
            "an emulator's system file must replace one of the same name");

    // An update changes a file that was copied
    WriteText(addonResources + "/system/core/data.txt", "v2, longer");
    WriteText(addonResources + "/system/same.txt", "same, updated");
    addonVersion = "2";
    recreate();
    Require(ReadText(shared + "core/data.txt") == "v2, longer", "an earlier copy must be updated");
    Require(ReadText(shared + "same.txt") == "same, updated", "an update must replace every copy");

    // Someone changes the copy, then another update comes
    WriteText(shared + "core/data.txt", "edited");
    WriteText(addonResources + "/system/core/data.txt", "v3");
    addonVersion = "3";
    recreate();
    Require(ReadText(shared + "core/data.txt") == "v3",
            "an update must replace a copy changed since");

    // A copy is deleted while nothing else changes
    std::remove((shared + "bios.bin").c_str());
    recreate();
    Require(ReadText(shared + "bios.bin") == "resource bios", "a deleted copy must be made again");

    // A filesystem that can't rename over a file still gets an update
    filesystemCallbacks.rename_file = [](void*, const char* from, const char* to)
    {
      struct stat existing{};
      return ::stat(to, &existing) != 0 && std::rename(from, to) == 0;
    };
    WriteText(userResources + "/system/bios.bin", "resource bios 2");
    addonVersion = "4";
    recreate();
    Require(ReadText(shared + "bios.bin") == "resource bios 2",
            "a copy must be updated where files can't be renamed over");

    // A copy that can't be replaced at all is kept
    filesystemCallbacks.rename_file = [](void*, const char*, const char*) { return false; };
    WriteText(userResources + "/system/bios.bin", "resource bios 3");
    addonVersion = "5";
    recreate();
    Require(ReadText(shared + "bios.bin") == "resource bios 2", "a copy that can't be replaced must be kept");

    struct stat info{};
    Require(::stat((shared + "core/data.txt.partial").c_str(), &info) != 0 &&
                ::stat((shared + "bios.bin.partial").c_str(), &info) != 0 &&
                ::stat((shared + "bios.bin.previous").c_str(), &info) != 0,
            "no partial or set-aside copy may be left");
    Require(ReadText(shared + "other.bin") == "someone else's",
            "a file the emulator doesn't come with must be left alone");
    Require(ReadText(shared + "IPL.bin") == "newer dump",
            "a file put in the emulator's own folder must not be copied");
    std::remove(addonSettingsFile.c_str());
    std::puts("PASS: an emulator's system files are copied into the shared folder");
  }
  if (testNoFiles)
  {
    struct stat info{};
    Require(systemDirectory() == own,
            "an emulator that comes with no system files must be given its own folder");
    Require(::stat(own.c_str(), &info) == 0 && S_ISDIR(info.st_mode),
            "the emulator's own folder must be created");
    Require(::stat((addonResources + "/system").c_str(), &info) != 0,
            "the folder the emulator is installed in must be left alone");
    std::puts("PASS: an emulator with no system files is given its own folder");
  }
  if (testOwnFiles)
  {
    Require(systemDirectory() == own,
            "an emulator that comes with system files must be given its own folder for them");
    Require(ReadText(own + "/core/data.txt") == "v1" &&
                ReadText(own + "/bios.bin") == "shipped bios",
            "an emulator's system files must be copied into its own folder");

    // Kodi now lists the own folder first, and that folder isn't copied onto itself
    properties.resource_directories = ownResourceDirectories;
    properties.resource_directory_count = 2;
    WriteText(own + "/IPL.bin", "my dump");
    WriteText(own + "/bios.bin", "edited");
    WriteText(addonResources + "/system/core/data.txt", "v2");
    addonVersion = "2";
    logLines.clear();
    recreate();
    Require(systemDirectory() == own, "the emulator must keep its own folder");
    Require(ReadText(own + "/core/data.txt") == "v2", "an update must replace the copy");
    Require(ReadText(own + "/bios.bin") == "shipped bios",
            "an update must replace a copy changed since");
    Require(ReadText(own + "/IPL.bin") == "my dump",
            "a file the emulator doesn't come with must be left alone");

    Require(std::any_of(logLines.begin(), logLines.end(), [](const std::string& line)
                        { return line.find("copied 2 of 2 system files") != std::string::npos; }),
            "the emulator's own folder must not be copied onto itself");
    std::puts("PASS: an emulator's system files are copied into its own folder");
  }

  if (testCoreName)
  {
    const bool named = std::any_of(logLines.begin(), logLines.end(), [](const std::string& line)
                                   { return line.find("Libretro core:   reload_libretro") !=
                                            std::string::npos; });
    // An older Kodi's properties end before the name, so it isn't read
    Require(named != olderKodi, olderKodi ? "the name was read from an older Kodi"
                                          : "the libretro core name Kodi passed was not used");
    Require(gameFunctions.RCSetHardcoreEnabled(&game, true) ==
                (olderKodi ? GAME_ERROR_REJECTED : GAME_ERROR_NO_ERROR),
            olderKodi ? "hardcore must be refused without a libretro name"
                      : "hardcore must be accepted for a named core");
    std::printf("PASS: %s\n", scenario);
  }
  else if (testUnnamedHardcore)
  {
    Require(gameFunctions.RCSetHardcoreEnabled(&game, true) == GAME_ERROR_REJECTED,
            "hardcore must be refused for a core with no libretro name");
    Require(gameFunctions.RCSetHardcoreEnabled(&game, false) == GAME_ERROR_NO_ERROR,
            "turning hardcore off must always succeed");
    std::puts("PASS: hardcore refused for a core with no libretro name");
  }
  else if (testPadMouse)
  {
    static_assert(static_cast<unsigned>(RETRO_DEVICE_ID_JOYPAD_START) == RETRO_DEVICE_ID_MOUSE_RIGHT,
                  "the two buttons must share an ID");
    char pad[] = "pad", start[] = "start", mouse[] = "mouse", right[] = "right";
    char button4[] = "button4";
    char* padButtons[] = {start};
    char* mouseButtons[] = {right, button4};
    game_controller_layout layouts[2]{};
    layouts[0].controller_id = pad;
    layouts[0].digital_buttons = padButtons;
    layouts[0].digital_button_count = 1;
    layouts[1].controller_id = mouse;
    layouts[1].digital_buttons = mouseButtons;
    layouts[1].digital_button_count = 2;
    for (auto& layout : layouts)
      layout.provides_input = true;
    gameFunctions.SetControllerLayouts(&game, layouts, 2);
    const auto press = [&](GAME_PORT_TYPE port, const char* controller, const char* button)
    {
      game_input_event event{};
      event.type = GAME_INPUT_EVENT_DIGITAL_BUTTON;
      event.controller_id = controller;
      event.port_type = port;
      event.port_address = "/1";
      event.feature_name = button;
      event.digital_button.pressed = true;
      return gameFunctions.InputEvent(&game, &event);
    };
    const auto padStart = [&]()
    { return core.inputState(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_START) != 0; };
    const auto mouseRight = [&]()
    { return core.inputState(0, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_RIGHT) != 0; };
    const auto mouseButton4 = [&]()
    { return core.inputState(0, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_BUTTON_4) != 0; };

    Require(gameFunctions.ConnectController(&game, true, "/1", pad) &&
                press(GAME_PORT_CONTROLLER, pad, start),
            "the pad must take a press");
    Require(padStart(), "the core must see the pad's button");
    Require(!mouseRight(), "a pad's button must not be seen as a mouse button");

    Require(gameFunctions.EnableMouse(&game, true, mouse) && press(GAME_PORT_MOUSE, mouse, right),
            "the mouse must take a press");
    Require(mouseRight(), "the core must see the mouse's button");
    gameFunctions.EnableMouse(&game, false, "");

    // A console's mouse is plugged into a controller port
    Require(gameFunctions.ConnectController(&game, true, "/1", mouse) && !mouseRight() &&
                press(GAME_PORT_CONTROLLER, mouse, right),
            "a mouse in a controller port must take a press");
    Require(mouseRight(), "the core must see the button of a mouse in a controller port");
    Require(!padStart(), "a mouse button must not be seen as a pad's button");
    Require(!mouseButton4() && press(GAME_PORT_CONTROLLER, mouse, button4) && mouseButton4(),
            "the core must see the mouse's fourth button");
    std::puts("PASS: pad and mouse buttons aren't mixed up");
  }
  else if (testHardcoreNextCore)
  {
    retro_variable options[] = {{"snes9x_region", "Region; auto|ntsc|pal"}, {nullptr, nullptr}};
    const auto region = [&]()
    {
      Require(environment(RETRO_ENVIRONMENT_SET_VARIABLES, options), "option registration failed");
      Require(functions.setting_change_string(interface.addonBase, "snes9x_region", "pal") ==
                  ADDON_STATUS_OK,
              "setting change failed");
      retro_variable value{"snes9x_region", nullptr};
      Require(environment(RETRO_ENVIRONMENT_GET_VARIABLE, &value) && value.value != nullptr,
              "option lookup failed");
      return std::string(value.value);
    };
    Require(gameFunctions.RCSetHardcoreEnabled(&game, true) == GAME_ERROR_NO_ERROR,
            "hardcore must be accepted for a named core");
    Require(region() == "auto", "hardcore must hold back a value it doesn't allow");

    // Kodi only sends the modes to a signed-in player, so the next core is
    // told nothing about hardcore after signing out
    recreate();
    Require(gameFunctions.SetRetroAchievementsCredentials(&game, "", "") == GAME_ERROR_NO_ERROR,
            "signing out failed");
    Require(region() == "pal", "the previous core's hardcore mode held a setting back");
    std::printf("PASS: %s\n", scenario);
  }
  else if (testVfs)
  {
    retro_vfs_interface_info vfsInfo{5, nullptr};
    Require(environment(RETRO_ENVIRONMENT_GET_VFS_INTERFACE, &vfsInfo) && vfsInfo.iface != nullptr &&
                vfsInfo.required_interface_version == 5, "VFS v5 must be offered");
    const retro_vfs_interface* vfs = vfsInfo.iface;

    const std::string source = vfsRoot + "/source.bin";
    std::vector<char> contents(300 * 1024);
    for (size_t i = 0; i < contents.size(); ++i)
      contents[i] = static_cast<char>(i * 31 % 251);
    std::FILE* file = std::fopen(source.c_str(), "wb");
    Require(file != nullptr && std::fwrite(contents.data(), 1, contents.size(), file) == contents.size(),
            "source file must be writable");
    std::fclose(file);
    struct stat sourceInfo{};
    ::stat(source.c_str(), &sourceInfo);

    int64_t size = 0;
    Require(vfs->stat_64(source.c_str(), &size) == RETRO_VFS_STAT_IS_VALID &&
                size == static_cast<int64_t>(contents.size()), "stat_64 must report the size");
    int64_t mtime = 0;
    Require(vfs->get_mtime(source.c_str(), &mtime) == 0 && mtime == sourceInfo.st_mtime,
            "get_mtime must report the modification time");
    Require(vfs->get_mtime((vfsRoot + "/missing").c_str(), &mtime) == -1,
            "get_mtime must fail for a missing file");
    Require(vfs->set_mtime(source.c_str(), 0) == -1 && vfs->set_readonly(source.c_str(), 1) == -1,
            "what Kodi can't do must report failure");

    // Copied in steps, into folders that don't exist yet
    const std::string destination = vfsRoot + "/new/folder/copy.bin";
    retro_vfs_copy_handle* copy = vfs->copy_begin(source.c_str(), destination.c_str(), 0);
    Require(copy != nullptr, "a copy must start and create the missing folders");
    int status;
    int steps = 0;
    int64_t done = 0;
    int64_t total = 0;
    while ((status = vfs->copy_step(copy, 100 * 1024, &done, &total)) == RETRO_VFS_COPY_RUNNING)
      Require(++steps < 10, "a copy must finish");
    Require(status == RETRO_VFS_COPY_DONE && steps >= 2 && done == total &&
                total == static_cast<int64_t>(contents.size()), "a copy must move every byte in steps");
    Require(vfs->copy_close(copy) == 0, "a finished copy must close cleanly");
    Require(ReadWholeFile(destination) == contents, "the copy must match the source");

    Require(vfs->copy_begin(source.c_str(), destination.c_str(), 0) == nullptr,
            "an existing file must not be overwritten without the flag");
    Require(vfs->copy_begin(source.c_str(), source.c_str(), RETRO_VFS_COPY_OVERWRITE) == nullptr,
            "a file must not be copied onto itself");
    Require(vfs->copy_begin(vfsRoot.c_str(), (vfsRoot + "/folder-copy").c_str(), 0) == nullptr,
            "a folder must not be copied");

    // Cancelled part way: the partial file goes
    copy = vfs->copy_begin(source.c_str(), destination.c_str(), RETRO_VFS_COPY_OVERWRITE);
    Require(copy != nullptr, "an overwrite must start with the flag");
    Require(vfs->copy_step(copy, 1024, &done, &total) == RETRO_VFS_COPY_RUNNING && done == 1024,
            "a step must move at most its budget");
    Require(vfs->copy_close(copy) == -1, "a cancelled copy must report failure");
    struct stat removed{};
    Require(::stat(destination.c_str(), &removed) != 0, "a cancelled copy must be removed");

    // A source that can't be read leaves the file it would have replaced
    const std::string unreadable = vfsRoot + "/unreadable.bin";
    file = std::fopen(unreadable.c_str(), "wb");
    Require(file != nullptr && std::fputs("source", file) >= 0, "unreadable file must be writable");
    std::fclose(file);
    file = std::fopen(destination.c_str(), "wb");
    Require(file != nullptr && std::fputs("kept", file) >= 0, "destination must be writable");
    std::fclose(file);
    Require(vfs->copy_begin(unreadable.c_str(), destination.c_str(), RETRO_VFS_COPY_OVERWRITE) ==
                nullptr, "a copy must not start from a source that can't be read");
    const std::vector<char> kept = ReadWholeFile(destination);
    Require(std::string(kept.begin(), kept.end()) == "kept",
            "a failed overwrite must leave the destination alone");
    std::remove(unreadable.c_str());

    // A source that ends early fails the copy and the partial file goes
    const std::string shrinking = vfsRoot + "/shrinking.bin";
    file = std::fopen(shrinking.c_str(), "wb");
    Require(file != nullptr && std::fwrite(contents.data(), 1, contents.size(), file) == contents.size(),
            "shrinking file must be writable");
    std::fclose(file);
    copy = vfs->copy_begin(shrinking.c_str(), destination.c_str(), RETRO_VFS_COPY_OVERWRITE);
    Require(copy != nullptr, "an overwrite must start with the flag");
    Require(::truncate(shrinking.c_str(), 1000) == 0, "shrinking file must be truncatable");
    while ((status = vfs->copy_step(copy, 0, &done, &total)) == RETRO_VFS_COPY_RUNNING)
      ;
    Require(status == RETRO_VFS_COPY_FAILED && done == 1000,
            "a source that ends before its size must fail the copy");
    Require(vfs->copy_close(copy) == -1, "a failed copy must report failure");
    Require(::stat(destination.c_str(), &removed) != 0, "a failed copy must be removed");
    std::remove(shrinking.c_str());

    // Entries described without opening them
    retro_vfs_dir_handle* directory = vfs->opendir(vfsRoot.c_str(), false);
    Require(directory != nullptr, "opendir must succeed");
    bool sawSource = false;
    bool sawFolder = false;
    while (vfs->readdir(directory))
    {
      const std::string name = vfs->dirent_get_name(directory);
      int64_t entrySize = -1;
      int64_t entryTime = -1;
      const int flags = vfs->dirent_stat(directory, &entrySize, &entryTime);
      if (name == "source.bin")
      {
        sawSource = flags == RETRO_VFS_STAT_IS_VALID && entrySize == size &&
                    entryTime == sourceInfo.st_mtime;
      }
      else if (name == "new")
      {
        sawFolder = flags == (RETRO_VFS_STAT_IS_VALID | RETRO_VFS_STAT_IS_DIRECTORY) &&
                    entrySize == 0;
      }
    }
    vfs->closedir(directory);
    Require(sawSource && sawFolder, "dirent_stat must describe files and folders");

    std::remove(source.c_str());
    ::rmdir((vfsRoot + "/new/folder").c_str());
    ::rmdir((vfsRoot + "/new").c_str());
    ::rmdir(vfsRoot.c_str());
    std::printf("PASS: %s\n", scenario);
  }
  else if (testVideo)
  {
    retro_pixel_format format = RETRO_PIXEL_FORMAT_RGB565;
    unsigned rotation = 1;
    Require(environment(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &format),
            "core A pixel format registration failed");
    Require(environment(RETRO_ENVIRONMENT_SET_ROTATION, &rotation),
            "core A rotation registration failed");
    for (unsigned cycle = 0; cycle < 2; ++cycle)
    {
      if (cycle != 0)
      {
        functions.destroy(interface.addonBase);
        Require(streams.empty(), "core A teardown left streams open");
        Require(core.deinitializations == 1 && core.unloads == 1 &&
                    !core.deinitializedWithContent, "core A teardown failed");
        interface.addonBase = nullptr;
        interface.globalSingleInstance = nullptr;
        const ADDON_STATUS nextStatus = create(&interface);
        Require(nextStatus == ADDON_STATUS_OK || nextStatus == ADDON_STATUS_NEED_SETTINGS,
                "core B creation failed");
      }
      Require(core.initializations == cycle + 1, "core initialization missing");
      Require(gameFunctions.LoadGame(&game, "reload.test") == GAME_ERROR_NO_ERROR,
              "video core load failed");
      game_system_timing timing{};
      Require(gameFunctions.GetGameTiming(&game, &timing) == GAME_ERROR_NO_ERROR,
              "video core timing failed");
      Require(timing.fps == 70.0 && timing.sample_rate == 48000.0, "incorrect timing");
      Require(gameFunctions.RunFrame(&game) == GAME_ERROR_NO_ERROR, "video core frame failed");
      Require(videoFormats.size() == cycle + 1 && videoRotations.size() == cycle + 1 &&
                  videoPackets == cycle + 1, "video stream or frame missing");
      const GAME_PIXEL_FORMAT expectedFormat =
          cycle == 0 ? GAME_PIXEL_FORMAT_RGB565 : GAME_PIXEL_FORMAT_0RGB1555;
      const GAME_VIDEO_ROTATION expectedRotation =
          cycle == 0 ? GAME_VIDEO_ROTATION_90_CCW : GAME_VIDEO_ROTATION_0;
      std::printf("Core %c: format=%d (expected %d), rotation=%d (expected %d)\n",
                  'A' + cycle, videoFormats.back(), expectedFormat,
                  videoRotations.back(), expectedRotation);
      Require(videoFormats.back() == expectedFormat, "core video format leaked or was reset early");
      Require(videoRotations.back() == expectedRotation, "core rotation leaked or was reset early");
    }
    std::puts("PASS: video format and rotation reset across retained-wrapper core lifetimes");
  }
  else if (testSettings)
  {
    const char* keys[] = {"core_a_option", "core_b_option", "core_c_option"};
    const char* gameKeys[] = {"core_a_game_option", "core_b_game_option", "core_c_game_option"};
    const char* profiles[] = {"/unused-reload-test", "/unused-core-b", "/unused-core-c"};
    const auto declare = [&](unsigned cycle, const std::vector<const char*>& declared)
    {
      if (cycle == 0)
      {
        std::vector<retro_variable> options;
        for (const char* key : declared)
          options.push_back({key, "Core A option; first|second"});
        options.push_back({nullptr, nullptr});
        Require(environment(RETRO_ENVIRONMENT_SET_VARIABLES, options.data()),
                "legacy registration failed");
      }
      else if (cycle == 1)
      {
        std::vector<retro_core_option_definition> options(declared.size() + 1);
        for (size_t i = 0; i < declared.size(); ++i)
        {
          options[i].key = declared[i];
          options[i].desc = "Core B option";
          options[i].values[0].value = "first";
          options[i].values[1].value = "second";
          options[i].default_value = "second";
        }
        Require(environment(RETRO_ENVIRONMENT_SET_CORE_OPTIONS, options.data()),
                "v1 registration failed");
      }
      else
      {
        std::vector<retro_core_option_v2_definition> options(declared.size() + 1);
        for (size_t i = 0; i < declared.size(); ++i)
        {
          options[i].key = declared[i];
          options[i].desc = "Core C option";
          options[i].values[0].value = "first";
          options[i].values[1].value = "second";
          options[i].default_value = "second";
        }
        retro_core_options_v2 definitions{nullptr, options.data()};
        Require(environment(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2, &definitions),
                "v2 registration failed");
      }
    };
    const auto valueOf = [&](const char* key)
    {
      retro_variable value{key, nullptr};
      Require(environment(RETRO_ENVIRONMENT_GET_VARIABLE, &value), "option lookup failed");
      return value.value;
    };
    for (unsigned cycle = 0; cycle < 3; ++cycle)
    {
      if (cycle != 0)
      {
        functions.destroy(interface.addonBase);
        interface.addonBase = nullptr;
        interface.globalSingleInstance = nullptr;
        properties.profile_directory = profiles[cycle];
        const ADDON_STATUS nextStatus = create(&interface);
        Require(nextStatus == ADDON_STATUS_OK || nextStatus == ADDON_STATUS_NEED_SETTINGS,
                "next core creation failed");
      }
      bool changed = false;
      Require(environment(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE, &changed) && changed,
              "new core must start with changed settings");
      const char* defaultValue = cycle == 0 ? "first" : "second";
      declare(cycle, {keys[cycle]});
      const char* value = valueOf(keys[cycle]);
      Require(value && std::strcmp(value, defaultValue) == 0,
              "current core option missing or incorrect");
      Require(environment(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE, &changed) && !changed,
              "reading settings must clear changed flag");

      // Kodi changes the option, then the core declares its options again,
      // adding one once a game is loaded
      const char* kodiValue = cycle == 0 ? "second" : "first";
      Require(functions.setting_change_string(interface.addonBase, keys[cycle], kodiValue) ==
                  ADDON_STATUS_OK,
              "setting change failed");
      value = valueOf(keys[cycle]);
      Require(value && std::strcmp(value, kodiValue) == 0, "Kodi's value must reach the core");
      declare(cycle, {keys[cycle], gameKeys[cycle]});
      Require(environment(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE, &changed) && changed,
              "an option declared later must be reported as a change");
      value = valueOf(gameKeys[cycle]);
      Require(value && std::strcmp(value, defaultValue) == 0,
              "an option declared later must be answered with its default");
      value = valueOf(keys[cycle]);
      Require(value && std::strcmp(value, kodiValue) == 0,
              "declaring options again must keep their values");

      for (unsigned previous = 0; previous < cycle; ++previous)
      {
        Require(valueOf(keys[previous]) == nullptr && valueOf(gameKeys[previous]) == nullptr,
                "previous core option survived teardown");
      }
    }
    std::puts("PASS: core settings and change notification across three lifetimes");
  }
  else if (testSettingsFile)
  {
    // Without a settings file, then with one, then without again, using both
    // ways a core registers its options
    for (unsigned cycle = 0; cycle < 4; ++cycle)
    {
      coreSettingsFile = cycle == 1 || cycle == 2;
      const bool legacy = cycle % 2 == 0;
      if (cycle != 0)
      {
        functions.destroy(interface.addonBase);
        interface.addonBase = nullptr;
        interface.globalSingleInstance = nullptr;
        const ADDON_STATUS nextStatus = create(&interface);
        Require(nextStatus == ADDON_STATUS_OK || nextStatus == ADDON_STATUS_NEED_SETTINGS,
                "next core creation failed");
      }
      const unsigned lookupsBefore = settingLookups;
      const char* key = legacy ? "core_legacy_option" : "core_v2_option";
      if (legacy)
      {
        retro_variable options[] = {{key, "Legacy option; first|second"}, {nullptr, nullptr}};
        Require(environment(RETRO_ENVIRONMENT_SET_VARIABLES, options), "legacy registration failed");
      }
      else
      {
        retro_core_option_v2_definition options[2]{};
        options[0].key = key;
        options[0].desc = "V2 option";
        options[0].values[0].value = "first";
        options[0].values[1].value = "second";
        options[0].default_value = "second";
        retro_core_options_v2 definitions{nullptr, options};
        Require(environment(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2, &definitions),
                "v2 registration failed");
      }
      const char* expected = coreSettingsFile ? (legacy ? "second" : "first")
                                              : (legacy ? "first" : "second");
      retro_variable value{key, nullptr};
      Require(environment(RETRO_ENVIRONMENT_GET_VARIABLE, &value) && value.value &&
                  std::strcmp(value.value, expected) == 0,
              "option must hold Kodi's value with a settings file and its default without");
      Require(settingLookups - lookupsBefore == (coreSettingsFile ? 1u : 0u),
              "Kodi must be asked only when the add-on has a settings file");
    }
    const auto count = [](const char* text)
    {
      return std::count_if(logLines.begin(), logLines.end(), [text](const std::string& line)
                           { return line.find(text) != std::string::npos; });
    };
    Require(count("not found by Kodi") == 0, "a missing settings file must not log per option");
    Require(count("has no settings") == 2, "a missing settings file must be logged once per core");
    std::puts("PASS: options are looked up in Kodi only when the core's add-on has settings");
  }
  else if (testMemoryMap)
  {
    Require(core.initializations == 1 && core.acceptedMemoryMaps == 1,
            "retro_init memory map was not accepted");
    Require(!environment(RETRO_ENVIRONMENT_SET_MEMORY_MAPS, nullptr), "null map must fail");
    retro_memory_map invalid{nullptr, 1};
    Require(!environment(RETRO_ENVIRONMENT_SET_MEMORY_MAPS, &invalid), "invalid map must fail");
    const auto checkMemory = [&](uint8_t expected)
    {
      uint8_t* data = nullptr;
      size_t size = 0;
      Require(gameFunctions.GetMemory(&game, GAME_MEMORY_SYSTEM_RAM, &data, &size) == GAME_ERROR_NO_ERROR,
              "flat memory ABI failed");
      Require(data && size == 16 && data[0] == expected, "wrong current core buffer");
      Require(gameFunctions.GetMemory(&game, GAME_MEMORY_SAVE_RAM, &data, &size) == GAME_ERROR_NO_ERROR &&
                  !data && !size, "unavailable type must keep success ABI with empty outputs");
    };
    const auto load = [&]
    {
      Require(gameFunctions.LoadGame(&game, "reload.test") == GAME_ERROR_NO_ERROR, "memory load failed");
      game_system_timing timing{};
      Require(gameFunctions.GetGameTiming(&game, &timing) == GAME_ERROR_NO_ERROR, "memory timing failed");
    };
    const auto unload = [&]
    {
      Require(gameFunctions.UnloadGame(&game) == GAME_ERROR_NO_ERROR, "memory unload failed");
      uint8_t* data = reinterpret_cast<uint8_t*>(1);
      size_t size = 123;
      Require(gameFunctions.GetMemory(&game, GAME_MEMORY_SYSTEM_RAM, &data, &size) == GAME_ERROR_NO_ERROR &&
                  !data && !size, "unloaded memory must be empty without changing success ABI");
      Require(core.memoryQueriesAfterUnload == 0, "called core memory outside content lifetime");
    };
    const bool runtime = std::strcmp(scenario, "memory_map_runtime_replace") == 0;
    const bool failed = std::strcmp(scenario, "memory_map_failed_load") == 0;
    if (failed)
    {
      core.publishLoadMap = true;
      core.failedLoads = 1;
      Require(gameFunctions.LoadGame(&game, "reload.test") == GAME_ERROR_FAILED,
              "fixture must fail after publishing content map");
      Require(core.acceptedMemoryMaps == 2 && core.unloads == 0,
              "failed load was not handled without retro_unload_game");
      core.publishLoadMap = false; // Retry intentionally supplies no new map.
      load();
      checkMemory(0x22);
      unload();
    }
    else
    {
      load(); // No replacement: init map remains current.
      checkMemory(0x11);
      unload();
      core.publishLoadMap = true;
      load();
      checkMemory(0x22);
      if (runtime)
      {
        core.replaceMapOnRun = true;
        core.invalidMapOnRun = true;
        Require(gameFunctions.RunFrame(&game) == GAME_ERROR_NO_ERROR, "runtime replacement frame failed");
        checkMemory(0x33);
        Require(core.runtimeReplacements == 1 && core.rejectedMemoryMaps == 1 &&
                    core.acceptedMemoryMaps == 3, "runtime map callback results lost");
      }
      unload();
    }
    core.publishLoadMap = false;
    const auto maps = core.memoryMapCalls;
    Require(gameFunctions.LoadStandalone(&game) == GAME_ERROR_NO_ERROR, "retained standalone load failed");
    checkMemory(runtime ? 0x33 : 0x22);
    Require(core.memoryMapCalls == maps && core.initializations == 1,
            "retained load must not require reinitializing core or republishing map");
    // Leave content loaded: destruction must unload it before retro_deinit.
    std::printf("PASS: %s\n", scenario);
  }
  else if (testFailedLoad)
  {
    const auto load = [&]
    {
      return standaloneFailure ? gameFunctions.LoadStandalone(&game)
                               : gameFunctions.LoadGame(&game, "reload.test");
    };
    const auto checkCleared = [&]
    {
      Require(streams.empty(), "failed load left a stream open");
      Require(negotiated.context_type == GAME_HW_CONTEXT_NONE && !hardwareRefused,
              "failed load retained frontend hardware negotiation");
      const auto resets = core.resets;
      const auto destroys = core.destroys;
      gameFunctions.HwContextReset(&game);
      gameFunctions.HwContextDestroy(&game);
      Require(core.resets == resets && core.destroys == destroys,
              "failed load retained core hardware callbacks");
      Require(core.failedCallbacks == 0, "callback from failed load was invoked");
    };
    const auto runAndUnload = [&]
    {
      game_system_timing timing{};
      Require(gameFunctions.GetGameTiming(&game, &timing) == GAME_ERROR_NO_ERROR,
              "retry timing failed");
      contextCurrent = core.hardware;
      Require(gameFunctions.RunFrame(&game) == GAME_ERROR_NO_ERROR, "retry frame failed");
      contextCurrent = false;
      DestroyHardwareContexts();
      Require(gameFunctions.UnloadGame(&game) == GAME_ERROR_NO_ERROR, "retry unload failed");
      checkCleared();
    };

    if (memoryRetry)
    {
      core.hardware = true;
      core.failedLoads = 1;
      core.softwareAfterFailure = true;
      Require(load() == GAME_ERROR_NO_ERROR, "memory-to-path retry failed");
      Require(core.loadAttempts == 2 && core.memoryAttempts == 1,
              "memory-to-path fallback was not exercised");
      runAndUnload();
      Require(videoPackets == 1 && hardwareOpens == 0 && core.resets == 0 && core.destroys == 0,
              "software fallback inherited failed hardware load");
    }
    else
    {
      for (unsigned cycle = 0; cycle < 6; ++cycle)
      {
        core.hardware = cycle != 4;
        core.emitFailureFrame = cycle == 4;
        core.probeBeforeLoad = cycle == 3;
        core.failedLoads = 1;
        backend = cycle == 5 ? HardwareBackend::None : HardwareBackend::OpenGL;
        Require(load() == GAME_ERROR_FAILED, "fixture load should fail");
        checkCleared();
        Require(core.resets == 0 && core.destroys == 0 && hardwareOpens == 0,
                "failed negotiation created or destroyed core GPU state");
      }
      backend = HardwareBackend::OpenGL;
      core.failedLoads = 0;
      core.probeBeforeLoad = false;
      core.hardware = false;
      core.emitFailureFrame = false;
      Require(videoPackets == 1 && audioPackets == 1,
              "failed load did not exercise stream creation");
      Require(load() == GAME_ERROR_NO_ERROR, "retained software retry failed");
      runAndUnload();
      Require(videoPackets == 2 && hardwareOpens == 0, "software retry inherited hardware mode");
      core.hardware = true;
      Require(load() == GAME_ERROR_NO_ERROR, "retained hardware retry failed");
      Require(negotiated.context_type != GAME_HW_CONTEXT_NONE,
              "successful load lost its hardware negotiation");
      gameFunctions.HwContextDestroy(&game);
      Require(core.destroys == 0, "destroy callback ran before context reset");
      runAndUnload();
      Require(hardwarePackets == 1 && core.resets == 1 && core.destroys == 1,
              "hardware retry did not preserve normal context lifecycle");
    }
    std::printf("PASS: %s\n", scenario);
  }
  else if (testGrowth)
  {
    Require(gameFunctions.LoadGame(&game, "reload.test") == GAME_ERROR_NO_ERROR, "growth load failed");
    game_system_timing timing{};
    Require(gameFunctions.GetGameTiming(&game, &timing) == GAME_ERROR_NO_ERROR, "growth timing failed");
    for (unsigned frame = 0; frame < 5; ++frame)
    {
      contextCurrent = true;
      Require(gameFunctions.RunFrame(&game) == GAME_ERROR_NO_ERROR, "growth frame failed");
      contextCurrent = false;
      Require(core.geometryFramebuffer == 42, "maximum change invalidated cached framebuffer");
      Require(core.resets == 1 && core.destroys == 0 && hardwareOpens == 1 && hardwareStarts == 1 &&
                  hardwareCloses == 0, "maximum change reopened hardware context");
    }
    const std::vector<std::pair<unsigned, unsigned>> expectedSizes = {
        {320, 240}, {640, 480}, {640, 480}, {320, 240},
        {800, 480}, {800, 480}, {800, 600}, {800, 600}};
    Require(framebufferSizes == expectedSizes, "maximum changes requested incorrect framebuffer sizes");
    Require(hardwarePackets == 5, "frames missing after maximum changes");
    DestroyHardwareContexts();
    Require(gameFunctions.UnloadGame(&game) == GAME_ERROR_NO_ERROR, "growth unload failed");
    Require(streams.empty() && core.destroys == 1, "growth stream did not close exactly once");
    std::puts("PASS: growth, shrink, repeated growth, ignored SET_GEOMETRY maximum and cached FBO");
  }
  else if (testPreference || testHandoff)
  {
    const auto unload = [&]
    {
      DestroyHardwareContexts();
      Require(gameFunctions.UnloadGame(&game) == GAME_ERROR_NO_ERROR, "unload failed");
      Require(streams.empty(), "unload left streams open");
      negotiated = {};
      hardwareRefused = false;
    };
    const auto runFrame = [&]
    {
      game_system_timing timing{};
      Require(gameFunctions.GetGameTiming(&game, &timing) == GAME_ERROR_NO_ERROR,
              "timing failed after preference or retained load");
      contextCurrent = core.hardware;
      Require(gameFunctions.RunFrame(&game) == GAME_ERROR_NO_ERROR, "frame failed");
      contextCurrent = false;
    };
    const auto queryPreference = [&]
    {
      for (unsigned query = 0; query < 2; ++query)
      {
        retro_hw_context_type preferred = RETRO_HW_CONTEXT_NONE;
        const bool available = environment(RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER, &preferred);
        Require(available == (backend != HardwareBackend::None), "incorrect preference availability");
        const auto expected = backend == HardwareBackend::OpenGL ? RETRO_HW_CONTEXT_OPENGL_CORE :
                              backend == HardwareBackend::OpenGLES ? RETRO_HW_CONTEXT_OPENGLES3 :
                                                                    RETRO_HW_CONTEXT_NONE;
        Require(preferred == expected, "preferred API is unavailable on frontend");
        Require(negotiated.context_type == GAME_HW_CONTEXT_NONE && !hardwareRefused,
                "preference probe left an accepted context or refusal");
        Require(streams.empty(), "preference probe opened a stream");
        core.contextType = preferred;
      }
    };
    const auto queryAfterNegotiation = [&]
    {
      const auto requests = negotiations;
      retro_hw_context_type preferred = RETRO_HW_CONTEXT_NONE;
      environment(RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER, &preferred);
      Require(negotiations == requests, "late preference query changed hardware negotiation");
      Require(negotiated.depth && negotiated.stencil && negotiated.bottom_left_origin,
              "late preference query lost negotiated context flags");
    };

    if (testPreference)
    {
      const auto availableBackend = backend;
      backend = HardwareBackend::None;
      queryPreference();
      backend = availableBackend;
      queryPreference();
      Require(!environment(RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER, nullptr),
              "null preference query should be declined");
      retro_hw_render_callback unavailable{};
      unavailable.context_type = RETRO_HW_CONTEXT_VULKAN;
      Require(!environment(RETRO_ENVIRONMENT_SET_HW_RENDER, &unavailable),
              "unavailable context was accepted after probing");
      Require(!unavailable.get_current_framebuffer && !unavailable.get_proc_address,
              "refused context left hardware callbacks installed");
      core.hardware = false;
      Require(gameFunctions.LoadGame(&game, "reload.test") == GAME_ERROR_NO_ERROR,
              "software load after preference failed");
      runFrame();
      Require(videoPackets == 1 && hardwareOpens == 0, "preference changed software fallback");
      Require(!hardwareRefused && negotiated.context_type == GAME_HW_CONTEXT_NONE,
              "software fallback retained hardware negotiation");
      unload();
      queryPreference();
    }

    if (backend != HardwareBackend::None)
    {
      core.hardware = true;
      Require(gameFunctions.LoadGame(&game, "reload.test") == GAME_ERROR_NO_ERROR,
              "SET_HW_RENDER after preference failed");
      if (testPreference)
        queryAfterNegotiation();
      runFrame();
      Require(hardwarePackets == 1 && core.resets == 1, "hardware negotiation did not render");
      if (testPreference)
        queryAfterNegotiation();
      unload();
      if (testPreference)
        queryPreference();
    }
    core.hardware = false;
    const auto pixels = videoPackets;
    const auto opens = hardwareOpens;
    Require(gameFunctions.LoadGame(&game, "reload.test") == GAME_ERROR_NO_ERROR,
            "retained software load failed");
    runFrame();
    Require(videoPackets == pixels + 1 && hardwareOpens == opens,
            "retained software load inherited hardware mode");
    unload();
    std::printf("PASS: %s\n", scenario);
  }
  else if (testHardware)
  {
    for (unsigned cycle = 0; cycle < 9; ++cycle)
    {
      failOpen = cycle == 1;
      failStart = cycle == 3;
      failFramebuffer = cycle == 5;
      zeroFramebuffer = cycle == 7;
      const bool failed = failOpen || failStart || failFramebuffer || zeroFramebuffer;
      const auto resets = core.resets;
      const auto destroys = core.destroys;
      const auto starts = hardwareStarts;
      const auto closes = hardwareCloses;
      const auto queries = framebufferQueries;
      Require(gameFunctions.LoadGame(&game, "reload.test") == GAME_ERROR_NO_ERROR,
              "hardware content load failed");
      game_system_timing timing{};
      const auto result = gameFunctions.GetGameTiming(&game, &timing);
      std::printf("Hardware cycle %u: timing result=%d\n", cycle + 1, result);
      Require((result == GAME_ERROR_NO_ERROR) == !failed, "incorrect hardware startup result");
      Require(hardwareOpens == cycle + 1, "hardware stream must open once per load");
      Require(hardwareStarts == starts + (failOpen ? 0 : 1), "hardware start count differs");
      const unsigned expectedResets = failOpen || failFramebuffer || zeroFramebuffer ? 0 : 1;
      Require(core.resets == resets + expectedResets, "core reset must occur exactly once after preflight");
      if (failed)
      {
        Require(streams.empty(), "failed hardware startup left an open stream");
        Require(!core.ready, "failed hardware startup left core GPU state alive");
      }
      else
      {
        Require(core.resetFramebuffer == 42, "reset must acquire framebuffer through installed handle");
        Require(core.frames == 0, "hardware startup ran a gameplay frame");
        Require(framebufferQueries > queries, "reopen reused a stale cached framebuffer");
        const auto sizeQueries = core.preframeSizeQueries;
        Require(gameFunctions.SerializeSize(&game) == 8, "preframe serialization size unavailable");
        Require(core.preframeSizeQueries == sizeQueries + 1, "size queried before GPU initialization");
        const uint8_t state[8]{};
        const auto restores = core.restores;
        Require(gameFunctions.Deserialize(&game, state, sizeof(state)) == GAME_ERROR_NO_ERROR,
                "preframe state restoration failed");
        Require(core.restores == restores + 1 && core.frames == 0, "restoration required a gameplay frame");
        const auto packets = hardwarePackets;
        for (unsigned frame = 0; frame < 4; ++frame)
        {
          contextCurrent = true;
          Require(gameFunctions.RunFrame(&game) == GAME_ERROR_NO_ERROR, "hardware frame failed");
          contextCurrent = false;
        }
        Require(hardwarePackets == packets + 4, "hardware frames were dropped");
        Require(core.resets == resets + 1, "libretro layered an extra reset over stream startup");
      }
      DestroyHardwareContexts();
      Require(core.destroys == destroys + expectedResets, "core must release GPU state before unload");
      Require(gameFunctions.UnloadGame(&game) == GAME_ERROR_NO_ERROR, "hardware unload failed");
      Require(streams.empty(), "hardware unload must close all streams");
      Require(hardwareCloses == closes + (failOpen ? 0 : 1), "hardware stream closed more than once");
      Require(core.destroys == destroys + expectedResets, "hardware context destroyed more than once");
      Require(core.destroysAfterUnload == 0, "hardware context destroyed after core unload");
    }
    std::puts("PASS: hardware reset, framebuffer, restoration, DAR, rotation, "
              "failures, and reload");
  }
  else if (testContentOverride)
  {
    Require(core.contentOverrideAccepted, "the core's content overrides were refused");
    // Asking whether overrides are supported must not clear them
    Require(environment(RETRO_ENVIRONMENT_SET_CONTENT_INFO_OVERRIDE, nullptr),
            "a core must be able to ask whether content overrides are supported");
    // The core itself asks for a full path, so only the override loads the game from memory.
    // Every game's data must outlive the later loads, until retro_deinit() returns.
    const std::pair<const char*, const char*> games[] = {{"/games/Reload.TEST", "/games"},
                                                         {"/games/Reload.TEST", "/games"},
                                                         {"/Reload.TEST", "/"},
                                                         {"E:\\Reload.TEST", "E:\\"}};
    unsigned load = 0;
    for (const auto& [path, directory] : games)
    {
      ++load;
      core.expectedDirectory = directory;
      Require(gameFunctions.LoadGame(&game, path) == GAME_ERROR_NO_ERROR, "load failed");
      Require(core.memoryAttempts == load, "the override must have the game loaded from memory");
      Require(core.gameInfoExtMatches,
              "GET_GAME_INFO_EXT must describe the game the core was given");
      Require(gameFunctions.RunFrame(&game) == GAME_ERROR_NO_ERROR, "running a frame failed");
      Require(gameFunctions.UnloadGame(&game) == GAME_ERROR_NO_ERROR, "unloading failed");
    }
  }
  else if (testKeptGameInfo)
  {
    Require(gameFunctions.LoadGame(&game, "reload.test") == GAME_ERROR_NO_ERROR, "load failed");
    Require(core.memoryAttempts == 1, "the game must reach the core from memory");
    // Calls after loading reuse the stack it ran on
    Require(gameFunctions.RunFrame(&game) == GAME_ERROR_NO_ERROR, "running a frame failed");
    Require(gameFunctions.Reset(&game) == GAME_ERROR_NO_ERROR, "reset failed");
    Require(core.resetFoundGameInfo, "the game info a core was given didn't last until reset");
    Require(gameFunctions.UnloadGame(&game) == GAME_ERROR_NO_ERROR, "unloading failed");
    std::printf("PASS: %s\n", scenario);
  }
  else if (testAudioThread)
  {
    Require(gameFunctions.LoadGame(&game, "reload.test") == GAME_ERROR_NO_ERROR,
            "audio thread content load failed");
    while (audioPackets < 10)
      std::this_thread::yield();
    Require(gameFunctions.UnloadGame(&game) == GAME_ERROR_NO_ERROR, "unloading failed");
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    {
      std::lock_guard<std::mutex> lock(streamsMutex);
      Require(streams.empty(), "audio after unload reopened a stream");
    }
    std::puts("PASS: audio from a core's own thread stays out of a closing stream");
  }
  else if (testAudioCallback)
  {
    for (unsigned cycle = 0; cycle < 2; ++cycle)
    {
      const bool standalone = cycle == 1;
      const GAME_ERROR loaded = standalone ? gameFunctions.LoadStandalone(&game)
                                           : gameFunctions.LoadGame(&game, "reload.test");
      Require(loaded == GAME_ERROR_NO_ERROR, "audio callback load failed");
      Require(core.audioEnabled, "the core's audio callback wasn't enabled after load");
      // Like Kodi, which asks for audio after each frame
      Require(gameFunctions.RunFrame(&game) == GAME_ERROR_NO_ERROR, "running a frame failed");
      Require(gameFunctions.AudioAvailable(&game) == GAME_ERROR_NO_ERROR,
              "asking for audio failed");
      Require(audioPackets == cycle + 1, "the core's audio callback gave no audio");
      Require(gameFunctions.UnloadGame(&game) == GAME_ERROR_NO_ERROR, "unloading failed");
      Require(!core.audioEnabled && core.audioDisables == cycle + 1,
              "the core's audio callback wasn't disabled when the game unloaded");
    }
    core.failAfterAudioCallback = true;
    Require(gameFunctions.LoadGame(&game, "reload.test") == GAME_ERROR_FAILED,
            "the failing load succeeded");
    core.failAfterAudioCallback = false;
    // A core that registers the callback for one game only, like xemu with Audio Thread off
    core.audioCallback = false;
    Require(gameFunctions.LoadGame(&game, "reload.test") == GAME_ERROR_NO_ERROR,
            "load without an audio callback failed");
    Require(!core.audioEnabled, "an earlier load's audio callback was enabled");
    Require(gameFunctions.AudioAvailable(&game) == GAME_ERROR_NOT_IMPLEMENTED,
            "an earlier load's audio callback was kept");
    Require(gameFunctions.UnloadGame(&game) == GAME_ERROR_NO_ERROR, "unloading failed");
    Require(core.audioDisablesAfterUnload == 0,
            "the core's audio callback was disabled after the core unloaded the game");
    std::printf("PASS: %s\n", scenario);
  }
  else if (testAudioCallbackAtStart)
  {
    for (unsigned cycle = 0; cycle < 2; ++cycle)
    {
      Require(gameFunctions.LoadGame(&game, "reload.test") == GAME_ERROR_NO_ERROR,
              "audio callback load failed");
      Require(core.audioEnabled, "the audio callback registered before any game wasn't enabled");
      Require(gameFunctions.AudioAvailable(&game) == GAME_ERROR_NO_ERROR,
              "the audio callback registered before any game was dropped");
      Require(gameFunctions.UnloadGame(&game) == GAME_ERROR_NO_ERROR, "unloading failed");
    }
    std::printf("PASS: %s\n", scenario);
  }
#if defined(HAVE_GAME_RUNAHEAD_API)
  else if (testShutdown)
  {
    Require(gameFunctions.LoadGame(&game, "reload.test") == GAME_ERROR_NO_ERROR,
            "shutdown load failed");
    game_system_timing timing{};
    Require(gameFunctions.GetGameTiming(&game, &timing) == GAME_ERROR_NO_ERROR,
            "shutdown timing failed");
    Require(gameFunctions.RunFrame(&game) == GAME_ERROR_NO_ERROR, "frame before shutdown failed");
    core.shutdownOnRun = true;
    Require(gameFunctions.RunFrameSpeculative(&game) == GAME_ERROR_NO_ERROR,
            "speculative frame failed");
    Require(gameCloses == 0, "speculative frame closed the game");
    Require(gameFunctions.RunFrame(&game) == GAME_ERROR_NO_ERROR, "shutdown frame failed");
    Require(gameCloses == 1, "real frame did not close the game");
    Require(gameFunctions.UnloadGame(&game) == GAME_ERROR_NO_ERROR, "shutdown unload failed");
    std::printf("PASS: %s\n", scenario);
  }
  else if (testMessage)
  {
    Require(gameFunctions.LoadGame(&game, "reload.test") == GAME_ERROR_NO_ERROR,
            "message load failed");
    game_system_timing timing{};
    Require(gameFunctions.GetGameTiming(&game, &timing) == GAME_ERROR_NO_ERROR,
            "message timing failed");
    core.messageOnRun = true;
    Require(gameFunctions.RunFrameSpeculative(&game) == GAME_ERROR_NO_ERROR,
            "speculative frame failed");
    Require(notifications == 0, "speculative frame showed a message");
    Require(gameFunctions.RunFrame(&game) == GAME_ERROR_NO_ERROR, "message frame failed");
    Require(notifications == 1, "real frame did not show the message");
    Require(gameFunctions.UnloadGame(&game) == GAME_ERROR_NO_ERROR, "message unload failed");
    std::printf("PASS: %s\n", scenario);
  }
  else if (olderGameApi)
  {
    Require(gameFunctions.RunFrameSpeculative == nullptr &&
                gameFunctions.SerializeSpeculative == nullptr &&
                gameFunctions.DeserializeSpeculative == nullptr,
            "an older Kodi's table was given run-ahead entries");
    std::printf("PASS: %s\n", scenario);
  }
#endif
  else
  {
    for (unsigned cycle = 0; cycle < 6; ++cycle)
    {
      const bool standalone = (cycle % 3 == 2);
      std::printf("Cycle %u (%s)\n", cycle + 1, standalone ? "standalone" : "content");
      const GAME_ERROR loaded = standalone ? gameFunctions.LoadStandalone(&game)
                                           : gameFunctions.LoadGame(&game, "reload.test");
      Require(loaded == GAME_ERROR_NO_ERROR, "load failed on retained addon instance");
      game_system_timing timing{};
      const GAME_ERROR timingResult = gameFunctions.GetGameTiming(&game, &timing);
      std::printf("  timing: %g FPS, %g Hz; result=%d\n", timing.fps, timing.sample_rate, timingResult);
      Require(timingResult == GAME_ERROR_NO_ERROR, "GetGameTiming failed after load");
      Require(timing.fps == 70.0 && timing.sample_rate == 48000.0, "incorrect timing");
      Require(gameFunctions.RunFrame(&game) == GAME_ERROR_NO_ERROR, "running frame failed");
      Require(videoPackets == cycle + 1, "video did not resume after load");
      Require(audioPackets == cycle + 1, "audio did not resume after load");
      Require(streams.size() == 2, "expected one audio and one video stream");
      Require(gameFunctions.UnloadGame(&game) == GAME_ERROR_NO_ERROR, "unloading failed");
      Require(streams.empty(), "unload must close all streams");
    }
  }
  functions.destroy(interface.addonBase);
  if (testLateCallbacks)
  {
    // A core's own threads can call it after retro_deinit()
    const char* directory = nullptr;
    Require(!environment(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &directory),
            "a destroyed instance answered the core");
    const unsigned int packets = videoPackets;
    const uint16_t frame[4]{};
    video(frame, 2, 2, 4);
    Require(videoPackets == packets, "a destroyed instance took a frame");
    std::printf("PASS: %s\n", scenario);
  }
  if (testContentOverride)
  {
    Require(core.persistentDataAtDeinit, "persistent game data must last until retro_deinit() returns");
    std::printf("PASS: %s\n", scenario);
  }
  if (testMemoryMap)
  {
    Require(core.deinitializations == 1 && !core.deinitializedWithContent,
            "destructor must unload retained content before core deinit");
    const unsigned unloads = core.unloads;
    Require(unloads == (std::strcmp(scenario, "memory_map_failed_load") == 0 ? 2u : 3u),
            "destruction did not unload content exactly once");
    retro_memory_map empty{nullptr, 0};
    Require(!environment(RETRO_ENVIRONMENT_SET_MEMORY_MAPS, &empty),
            "environment retained a destroyed addon owner");
    core.memoryMaps = false;
    // Kodi supplies a fresh host interface for a new addon. Its SDK leaves this
    // host-owned field set after destroy; reusing the fixture must reset it.
    interface.addonBase = nullptr;
    interface.globalSingleInstance = nullptr;
    const ADDON_STATUS secondStatus = create(&interface);
    Require(secondStatus == ADDON_STATUS_OK || secondStatus == ADDON_STATUS_NEED_SETTINGS,
            "second addon creation failed");
    Require(gameFunctions.LoadStandalone(&game) == GAME_ERROR_NO_ERROR, "second instance load failed");
    uint8_t* data = nullptr;
    size_t size = 0;
    Require(gameFunctions.GetMemory(&game, GAME_MEMORY_SYSTEM_RAM, &data, &size) == GAME_ERROR_NO_ERROR &&
                !data && !size, "second instance without memory must return empty success");
    Require(environment(RETRO_ENVIRONMENT_SET_MEMORY_MAPS, &empty), "new environment owner unavailable");
    functions.destroy(interface.addonBase);
    Require(core.deinitializations == 2 && !core.deinitializedWithContent,
            "second instance teardown failed");
  }
  dlclose(library);
  dlclose(coreLibrary);
  if (testSharedFiles || testNoFiles || testPadMouse)
    RemoveTree(sharedRoot);
  if (std::strcmp(scenario, "software") == 0)
    std::puts("PASS: timing, video, and audio survive six loads on one addon instance");
}
