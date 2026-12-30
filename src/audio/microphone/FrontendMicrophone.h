/*
 *  Copyright (C) 2026 Team Kodi (https://kodi.tv)
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE.md for more information.
 */

#pragma once

#include "IMicrophone.h"
#include "libretro-common/libretro.h"

#include <array>
#include <memory>

namespace LIBRETRO
{
  /*!
   * \brief The libretro microphone interface, over the platform's microphone
   */
  class CFrontendMicrophone
  {
  public:
    /*!
     * \brief Fill in the interface for RETRO_ENVIRONMENT_GET_MICROPHONE_INTERFACE
     *
     * \return False on platforms without microphone support
     */
    static bool GetInterface(retro_microphone_interface& microphoneInterface);

    /*!
     * \brief Close any microphones the core left open
     */
    void CloseAll();

    // The libretro API lets a core open several microphones, but RetroArch opens
    // only one at a time, so no core counts on more. Four leaves room for one per
    // player.
    static constexpr size_t MAX_MICROPHONES = 4;

    struct Microphone
    {
      bool bOpen = false;
      bool bCapturing = false;
      unsigned int rate = 0;
      std::unique_ptr<IMicrophone> device;
    };

    std::array<Microphone, MAX_MICROPHONES>& Slots() { return m_microphones; }

  private:
    // Handles point into this array, so one the core keeps after CloseAll() is
    // rejected rather than dangling
    std::array<Microphone, MAX_MICROPHONES> m_microphones;
  };
} // namespace LIBRETRO
