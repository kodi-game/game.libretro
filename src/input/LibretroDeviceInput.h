/*
 *  Copyright (C) 2015-2021 Team Kodi (https://kodi.tv)
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE.md for more information.
 */

#pragma once

#include <kodi/addon-instance/Game.h>
#include <mutex>

#include <set>
#include <string>
#include <vector>

namespace LIBRETRO
{
  class CButtonMapper;
  class CClientBridge;

  typedef unsigned int libretro_device_t;

  class CLibretroDeviceInput
  {
  public:
    CLibretroDeviceInput(const std::string &controllerId,
                         CButtonMapper& buttonMapper,
                         CClientBridge& clientBridge);

    bool  ButtonState(unsigned int buttonIndex) const;
    float AnalogButtonState(unsigned int buttonIndex) const;
    bool  AnalogStickState(unsigned int analogStickIndex, float& x, float& y) const;
    bool  AccelerometerState(float& x, float& y, float& z) const;
#if defined(HAVE_GAME_MOTION_API)
    bool  MotionState(game_motion_event& motion) const;
#endif
    int   RelativePointerDeltaX(void);
    int   RelativePointerDeltaY(void);
    bool  AbsolutePointerState(unsigned int pointerIndex, float& x, float& y) const;

    bool InputEvent(const game_input_event& event);

  private:
    /*!
     * \brief Report key to client
     */
    void SendKeyEvent(const std::string &controllerId,
                      const std::string &feature,
                      unsigned int keyIndex,
                      const game_key_event &keyEvent);

    CButtonMapper& m_buttonMapper;
    CClientBridge& m_clientBridge;

    //! \brief Features already reported, so each is logged once not per press
    std::set<std::string> m_reportedFeatures;
    std::set<std::string> m_unmappedFeatures;

    std::vector<game_digital_button_event> m_buttons;
    std::vector<game_analog_button_event>  m_analogButtons;
    std::vector<game_analog_stick_event>   m_analogSticks;
    std::vector<game_accelerometer_event>  m_accelerometers;
    std::vector<game_rel_pointer_event>    m_relativePointers;
    std::vector<game_abs_pointer_event>    m_absolutePointers;
    std::mutex                             m_relativePtrMutex;
#if defined(HAVE_GAME_MOTION_API)
    game_motion_event                      m_motion{};
    bool                                   m_hasMotion = false;
    mutable std::mutex                     m_motionMutex;
#endif
  };
}
