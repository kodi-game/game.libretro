/*
 *  Copyright (C) 2014-2021 Team Kodi (https://kodi.tv)
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE.md for more information.
 */

#include "FrontendBridge.h"
#include "LibretroEnvironment.h"
#include "LibretroTranslator.h"
#include "input/ButtonMapper.h"
#include "input/InputManager.h"
#include "client.h"

#include <algorithm>
#include <assert.h>
#include <chrono>
#include <kodi/General.h>
#include <stdio.h>

using namespace LIBRETRO;

#define S16NE_FRAMESIZE  4 // int16 L + int16 R

#define MAX_RUMBLE_STRENGTH  0xffff

#ifndef CONSTRAIN
  // Credit: https://stackoverflow.com/questions/8941262/constrain-function-port-from-arduino
  #define CONSTRAIN(amt, low, high)  ((amt) < (low) ? (low) : ((amt) > (high) ? (high) : (amt)))
#endif

void CFrontendBridge::LogFrontend(retro_log_level level, const char *fmt, ...)
{
  ADDON_LOG xbmcLevel;
  switch (level)
  {
  case RETRO_LOG_DEBUG: xbmcLevel = ADDON_LOG_DEBUG; break;
  case RETRO_LOG_INFO:  xbmcLevel = ADDON_LOG_INFO;  break;
  case RETRO_LOG_WARN:  xbmcLevel = ADDON_LOG_WARNING; break;
  case RETRO_LOG_ERROR: xbmcLevel = ADDON_LOG_ERROR; break;
  default:              xbmcLevel = ADDON_LOG_ERROR; break;
  }

  if (fmt == nullptr)
  {
    kodi::Log(xbmcLevel, "LogFrontend: (null format)");
    return;
  }

  char buffer[16384];

  va_list args;
  va_start(args, fmt);
  const int written = vsnprintf(buffer, sizeof(buffer), fmt, args);
  va_end(args);

  // vsnprintf returns:
  //   <0 : encoding/other error
  //   >=sizeof(buffer) : truncated
  if (written < 0)
  {
    kodi::Log(xbmcLevel, "LogFrontend: formatting error");
    return;
  }

  if (static_cast<size_t>(written) >= sizeof(buffer))
  {
    // Ensure terminator (vsnprintf already does, but be defensive)
    buffer[sizeof(buffer) - 1] = '\0';
    kodi::Log(xbmcLevel, "%s (truncated)", buffer);
    return;
  }

  kodi::Log(xbmcLevel, "%s", buffer);
}

void CFrontendBridge::VideoRefresh(const void* data, unsigned int width, unsigned int height, size_t pitch)
{
  CGameLibRetro* addon = CGameLibRetro::Current();
  if (addon == nullptr)
    return;

  // Logged once per session, for each kind of frame a core can send. A core
  // that shows nothing has either stopped calling this or is calling it in a
  // way the frontend does not turn into a picture, and the two look identical
  // from the outside.
  {
    static bool bLoggedHw = false;
    static bool bLoggedDupe = false;
    static bool bLoggedSw = false;

    bool* logged = (data == RETRO_HW_FRAME_BUFFER_VALID) ? &bLoggedHw
                   : (data == nullptr)                   ? &bLoggedDupe
                                                         : &bLoggedSw;
    if (!*logged)
    {
      *logged = true;
      kodi::Log(ADDON_LOG_INFO, "First %s frame from the core: %ux%u",
                (data == RETRO_HW_FRAME_BUFFER_VALID) ? "hardware"
                : (data == nullptr)                   ? "duplicate"
                                                      : "software",
                width, height);
    }
  }

  if (data == RETRO_HW_FRAME_BUFFER_VALID)
  {
    addon->Environment().Video().RenderHwFrame(width, height,
                                               addon->Environment().GetVideoRotation());
  }
  else if (data == nullptr)
  {
    // Libretro is sending a frame dupe command
    addon->Environment().Video().DupeFrame();
  }
  else
  {
    addon->Environment().Video().AddFrame(static_cast<const uint8_t*>(data),
                                          static_cast<unsigned int>(pitch * height),
                                          width,
                                          height,
                                          addon->Environment().GetVideoFormat(),
                                          addon->Environment().GetVideoRotation());
  }
}

void CFrontendBridge::AudioFrame(int16_t left, int16_t right)
{
  CGameLibRetro* addon = CGameLibRetro::Current();
  if (addon != nullptr)
    addon->Environment().Audio().AddFrame_S16NE(left, right);
}

size_t CFrontendBridge::AudioFrames(const int16_t* data, size_t frames)
{
  CGameLibRetro* addon = CGameLibRetro::Current();
  if (addon == nullptr)
    return frames;

  addon->Environment().Audio().AddFrames_S16NE(reinterpret_cast<const uint8_t*>(data),
                                               static_cast<unsigned int>(frames * S16NE_FRAMESIZE));

  return frames;
}

void CFrontendBridge::InputPoll(void)
{
  // Not needed
}

int16_t CFrontendBridge::InputState(unsigned int port, unsigned int device, unsigned int index, unsigned int id)
{
  CGameLibRetro* addon = CGameLibRetro::Current();
  if (addon == nullptr)
    return 0;

  int16_t inputState = 0;

  // According to libretro.h, device should already be masked, but just in case
  device &= RETRO_DEVICE_MASK;

  switch (device)
  {
  case RETRO_DEVICE_JOYPAD:
  case RETRO_DEVICE_KEYBOARD:
    // A core may ask for every joypad button at once instead of one at a time.
    // Without this the id falls through as an ordinary button index, runs off
    // the end of the button array and reads as zero -- which a core that
    // inverts the mask, as LRPS2 does for the active-low PS2 pad, reads as
    // every button held. The pad is then dead with nothing logged anywhere.
    if (device == RETRO_DEVICE_JOYPAD && id == RETRO_DEVICE_ID_JOYPAD_MASK)
    {
      for (unsigned int buttonId = 0; buttonId <= RETRO_DEVICE_ID_JOYPAD_R3; ++buttonId)
      {
        if (addon->Input().ButtonState(device, port, buttonId))
          inputState |= (1 << buttonId);
      }
    }
    else
    {
      inputState = addon->Input().ButtonState(device, port, id) ? 1 : 0;
    }
    break;

  case RETRO_DEVICE_MOUSE:
  case RETRO_DEVICE_LIGHTGUN:
    static_assert(RETRO_DEVICE_ID_MOUSE_X == RETRO_DEVICE_ID_LIGHTGUN_X, "RETRO_DEVICE_ID_MOUSE_X != RETRO_DEVICE_ID_LIGHTGUN_X");
    static_assert(RETRO_DEVICE_ID_MOUSE_Y == RETRO_DEVICE_ID_LIGHTGUN_Y, "RETRO_DEVICE_ID_MOUSE_Y != RETRO_DEVICE_ID_LIGHTGUN_Y");

    switch (id)
    {
      case RETRO_DEVICE_ID_MOUSE_X:
        inputState = addon->Input().DeltaX(device, port);
        break;
      case RETRO_DEVICE_ID_MOUSE_Y:
        inputState = addon->Input().DeltaY(device, port);
        break;
      default:
      {
        inputState = addon->Input().ButtonState(device, port, id) ? 1 : 0;
        break;
      }
    }
    break;

  case RETRO_DEVICE_ANALOG:
  {
    float value = 0.0f; // Axis value between -1 and 1

    if (index == RETRO_DEVICE_INDEX_ANALOG_BUTTON)
    {
      value = addon->Input().AnalogButtonState(port, id);
    }
    else
    {
      float x, y;
      if (addon->Input().AnalogStickState(port, index, x, y))
      {
        if (id == RETRO_DEVICE_ID_ANALOG_X)
        {
          value = x;
        }
        else if (id == RETRO_DEVICE_ID_ANALOG_Y)
        {
          value = -y; // y axis is inverted
        }
      }
    }

    const float clamped = std::max(-1.0f, std::min(1.0f, value));
    inputState = static_cast<int16_t>(clamped * 0x7fff);
    break;
  }

  case RETRO_DEVICE_POINTER:
  {
    float x, y;
    if (addon->Input().AbsolutePointerState(port, index, x, y))
    {
      if (id == RETRO_DEVICE_ID_POINTER_X)
      {
        inputState = (int)(x * 0x7fff);
      }
      else if (id == RETRO_DEVICE_ID_POINTER_Y)
      {
        inputState = (int)(y * 0x7fff);
      }
      else if (id == RETRO_DEVICE_ID_POINTER_PRESSED)
      {
        inputState = 1;
      }
    }
    break;
  }

  default:
    break;
  }

  return inputState;
}

uintptr_t CFrontendBridge::HwGetCurrentFramebuffer(void)
{
  CGameLibRetro* addon = CGameLibRetro::Current();
  if (addon == nullptr)
    return 0;

  return addon->Environment().Video().GetHwFramebuffer();
}

retro_proc_address_t CFrontendBridge::HwGetProcAddress(const char *sym)
{
  CGameLibRetro* addon = CGameLibRetro::Current();
  if (addon == nullptr)
    return nullptr;

  return addon->HwGetProcAddress(sym);
}

bool CFrontendBridge::RumbleSetState(unsigned int port, retro_rumble_effect effect, uint16_t strength)
{
  CGameLibRetro* addon = CGameLibRetro::Current();
  if (addon == nullptr)
    return false;

  std::string controllerId  = addon->Input().ControllerID(port);
  std::string address       = addon->Input().GetAddress(port);
  std::string libretroMotor = LibretroTranslator::GetMotorName(effect);
  std::string featureName   = addon->ButtonMapper().GetControllerFeature(controllerId, libretroMotor);
  float       magnitude     = static_cast<float>(strength) / MAX_RUMBLE_STRENGTH;

  if (controllerId.empty() || address.empty() || featureName.empty())
    return false;

  game_input_event eventStruct;
  eventStruct.type            = GAME_INPUT_EVENT_MOTOR;
  eventStruct.controller_id   = controllerId.c_str();
  eventStruct.port_address    = address.c_str();
  eventStruct.port_type       = GAME_PORT_CONTROLLER;
  eventStruct.feature_name    = featureName.c_str();
  eventStruct.motor.magnitude = CONSTRAIN(magnitude, 0.0f, 1.0f);

  addon->KodiInputEvent(eventStruct);
  return true;
}

void CFrontendBridge::LedSetState(int led, int state)
{
  if (CGameLibRetro::Current() == nullptr)
    return;

  // TODO
  kodi::Log(ADDON_LOG_DEBUG, "LED: %d, state: %d", led, state);
}

bool CFrontendBridge::SensorSetState(unsigned port, retro_sensor_action action, unsigned rate)
{
  CGameLibRetro* addon = CGameLibRetro::Current();
  if (addon == nullptr)
    return false;

  const bool bEnabled = (action == RETRO_SENSOR_ACCELEROMETER_ENABLE);

  addon->Input().EnableAnalogSensors(port, bEnabled);

#if defined(HAVE_GAME_MOTION_API)
  switch (action)
  {
  case RETRO_SENSOR_ACCELEROMETER_ENABLE:
  case RETRO_SENSOR_GYROSCOPE_ENABLE:
  {
    // A port has a sensor if its controller has sent a reading, or if the
    // controller's profile has one: cores like Cemu and Dolphin ask once, at
    // the start. Saying so for any other port would make a core like Dolphin
    // take a still reading over its own emulated motion.
    game_motion_event motion;
    return addon->Input().MotionState(port, motion) ||
           addon->Input().HasMotionProfile(port);
  }
  default:
    break;
  }
#endif

  return false;
}

float CFrontendBridge::SensorGetInput(unsigned port, unsigned id)
{
  CGameLibRetro* addon = CGameLibRetro::Current();
  if (addon == nullptr)
    return 0.0f;

#if defined(HAVE_GAME_MOTION_API)
  constexpr float STANDARD_GRAVITY = 9.80665f;

  // Kodi's axes are SDL's, for a controller held in front of you: Y up and Z
  // towards you. libretro's are those of a device at rest on a table: Y away
  // from you and Z up, as Dolphin reads them.
  game_motion_event motion;
  bool bHasMotion = addon->Input().MotionState(port, motion);
  if (!bHasMotion && addon->Input().HasMotionProfile(port))
  {
    // At rest until the controller sends a reading
    motion = {};
    motion.accel_y = STANDARD_GRAVITY;
    bHasMotion = true;
  }
  if (bHasMotion)
  {
    switch (id)
    {
    case RETRO_SENSOR_ACCELEROMETER_X:
      return motion.accel_x / STANDARD_GRAVITY;
    case RETRO_SENSOR_ACCELEROMETER_Y:
      return -motion.accel_z / STANDARD_GRAVITY;
    case RETRO_SENSOR_ACCELEROMETER_Z:
      return motion.accel_y / STANDARD_GRAVITY;
    case RETRO_SENSOR_GYROSCOPE_X:
      return motion.gyro_x;
    case RETRO_SENSOR_GYROSCOPE_Y:
      return -motion.gyro_z;
    case RETRO_SENSOR_GYROSCOPE_Z:
      return motion.gyro_y;
    default:
      break;
    }
  }
#endif

  float axisState = 0.0f;

  float x, y, z;
  if (addon->Input().AccelerometerState(port, x, y, z))
  {
    switch (id)
    {
    case RETRO_SENSOR_ACCELEROMETER_X:
      axisState = x;
      break;
    case RETRO_SENSOR_ACCELEROMETER_Y:
      axisState = y;
      break;
    case RETRO_SENSOR_ACCELEROMETER_Z:
      axisState = z;
      break;
    default:
      break;
    }
  }

  return axisState;
}

bool CFrontendBridge::StartCamera(void)
{
  return false; // Not implemented
}

void CFrontendBridge::StopCamera(void)
{
  // Not implemented
}

retro_time_t CFrontendBridge::PerfGetTimeUsec(void)
{
  return std::chrono::duration_cast<std::chrono::microseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

retro_perf_tick_t CFrontendBridge::PerfGetCounter(void)
{
  return 0; // Not implemented
}

uint64_t CFrontendBridge::PerfGetCpuFeatures(void)
{
  return 0; // Not implemented
}

void CFrontendBridge::PerfLog(void)
{
  // Not implemented
}

void CFrontendBridge::PerfRegister(retro_perf_counter *counter)
{
  // Not implemented
}

void CFrontendBridge::PerfStart(retro_perf_counter *counter)
{
  // Not implemented
}

void CFrontendBridge::PerfStop(retro_perf_counter *counter)
{
  // Not implemented
}

bool CFrontendBridge::StartLocation(void)
{
  return false; // Not implemented
}

void CFrontendBridge::StopLocation(void)
{
  // Not implemented
}

bool CFrontendBridge::GetLocation(double *lat, double *lon, double *horiz_accuracy, double *vert_accuracy)
{
  return false; // Not implemented
}

void CFrontendBridge::SetLocationInterval(unsigned interval_ms, unsigned interval_distance)
{
  // Not implemented
}

void CFrontendBridge::LocationInitialized(void)
{
  // Not implemented
}

void CFrontendBridge::LocationDeinitialized(void)
{
  // Not implemented
}
