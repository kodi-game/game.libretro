/*
 *  Copyright (C) 2014-2021 Team Kodi (https://kodi.tv)
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE.md for more information.
 */

#pragma once

#include "cheevos/Cheevos.h"
#include "filesystem/MissingFileWatcher.h"
#include "input/ButtonMapper.h"
#include "input/ControllerTopology.h"
#include "input/InputManager.h"
#include "libretro/ClientBridge.h"
#include "libretro/LibretroEnvironment.h"
#include "libretro/LibretroDLL.h"
#include "memory/LibretroMemory.h"
#include "settings/Settings.h"
#include "utils/Timer.h"

#include <kodi/addon-instance/Game.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace LIBRETRO
{
  class CGameInfoLoader;
}

class ATTR_DLL_LOCAL CGameLibRetro
  : public kodi::addon::CAddonBase,
    public kodi::addon::CInstanceGame
{
public:
  CGameLibRetro();
  ~CGameLibRetro() override;

  /*!
   * \brief The instance libretro's callbacks reach, as they carry no context
   *
   * \return Null outside the instance's lifetime
   */
  static CGameLibRetro* Current() { return s_current; }

  ADDON_STATUS Create() override;
  ADDON_STATUS SetSetting(const std::string& settingName, const kodi::addon::CSettingValue& settingValue) override;

  // --- Game operations ---------------------------------------------------------

  GAME_ERROR LoadGame(const std::string& url) override;
  GAME_ERROR LoadGameSpecial(SPECIAL_GAME_TYPE type, const std::vector<std::string>& urls) override;
  GAME_ERROR LoadStandalone() override;
  GAME_ERROR UnloadGame() override;
  GAME_ERROR GetGameTiming(game_system_timing& timing_info) override;
  GAME_REGION GetRegion() override;
  bool RequiresGameLoop() override { return true; }
  GAME_ERROR RunFrame() override;
#if defined(HAVE_GAME_RUNAHEAD_API)
  GAME_ERROR RunFrameSpeculative() override;
#endif
  GAME_ERROR Reset() override;

  // --- Hardware rendering operations -------------------------------------------

  GAME_ERROR HwContextReset() override;
  GAME_ERROR HwContextDestroy() override;

  // --- Audio operations --------------------------------------------------------

  GAME_ERROR AudioAvailable() override;

  // --- Input operations --------------------------------------------------------

  bool HasFeature(const std::string& controller_id, const std::string& feature_name) override;
  game_input_topology* GetTopology() override;
  void FreeTopology(game_input_topology* topology) override;
  void SetControllerLayouts(const std::vector<kodi::addon::GameControllerLayout>& controllers) override;
  bool EnableKeyboard(bool enable, const std::string& controller_id) override;
  bool EnableMouse(bool enable, const std::string& controller_id) override;
  bool ConnectController(bool connect, const std::string& port_address, const std::string& controller_id) override;
  bool InputEvent(const game_input_event& event) override;

  // --- Serialization operations ------------------------------------------------

  size_t SerializeSize() override;
  GAME_ERROR Serialize(uint8_t* data, size_t size) override;
  GAME_ERROR Deserialize(const uint8_t* data, size_t size) override;
#if defined(HAVE_GAME_RUNAHEAD_API)
  GAME_ERROR SerializeSpeculative(uint8_t* data, size_t size) override;
  GAME_ERROR DeserializeSpeculative(const uint8_t* data, size_t size) override;
#endif
  size_t AchievementStateSize() override;
  GAME_ERROR SerializeAchievements(uint8_t* data, size_t size) override;
  GAME_ERROR DeserializeAchievements(const uint8_t* data, size_t size) override;

  // --- Cheat operations --------------------------------------------------------

  GAME_ERROR CheatReset() override;
  GAME_ERROR GetMemory(GAME_MEMORY type, uint8_t*& data, size_t& size) override;
  GAME_ERROR SetCheat(unsigned int index, bool enabled, const std::string& code) override;

  // --- RCheevos ----------------------------------------------------------------
  GAME_ERROR SetRetroAchievementsCredentials(const std::string& username, const std::string& token) override;
  GAME_ERROR RCSetHardcoreEnabled(bool enabled) override;
  GAME_ERROR RCSetEncoreModeEnabled(bool enabled) override;
#if defined(HAVE_GAME_RC_ACHIEVEMENT_SETS)
  GAME_ERROR RCSetAchievementSetEnabled(unsigned int setId, bool enabled) override;
#endif
  GAME_ERROR ActivateAchievement(unsigned cheevo_id, const std::string& memAddrExpression) override;
  GAME_ERROR GetCheevoUrlId(const std::function<void(const std::string& achievementUrl,
                                                     unsigned int cheevoId)>& callback) override;

  // --- Disc control interface

  bool GetEjectState() override;
  GAME_ERROR SetEjectState(bool ejected) override;
  unsigned int GetImageIndex() override;
  GAME_ERROR SetImageIndex(unsigned int imageIndex) override;
  unsigned int GetImageCount() override;
  GAME_ERROR AddImageIndex() override;
  GAME_ERROR ReplaceImageIndex(unsigned int imageIndex, const std::string& filePath) override;
  GAME_ERROR RemoveImageIndex(unsigned int imageIndex) override;
  GAME_ERROR SetInitialImage(unsigned int imageIndex, const std::string& filePath) override;
  std::string GetImagePath(unsigned int imageIndex) override;
  std::string GetImageLabel(unsigned int imageIndex) override;

  LIBRETRO::CLibretroMemory& Memory() { return m_memory; }
  const LIBRETRO::CLibretroMemory& Memory() const { return m_memory; }

  LIBRETRO::CSettings& Settings() { return m_settings; }
  const LIBRETRO::CSettings& Settings() const { return m_settings; }

  LIBRETRO::CLibretroEnvironment& Environment() { return m_environment; }
  LIBRETRO::CInputManager& Input() { return m_input; }
  LIBRETRO::CCheevos& Cheevos() { return m_cheevos; }
  LIBRETRO::CButtonMapper& ButtonMapper() { return m_buttonMapper; }

  /*!
   * \brief Take a core's overrides for how files of some types are loaded
   */
  void SetContentInfoOverrides(const retro_system_content_info_override* overrides);

  /*!
   * \brief Get the extended info of the game the core was given, if any
   */
  const retro_game_info_ext* GetGameInfoExt() const;

private:
  struct ContentInfoOverride
  {
    bool needFullpath;
    bool persistentData;
  };

  bool LoadGameInternal(const retro_game_info* gameInfo);
  GAME_ERROR LoadFailure();
  void ReleaseGameInfo();

  static inline std::atomic<CGameLibRetro*> s_current{nullptr};

  LIBRETRO::Timer                         m_timer;
  LIBRETRO::CLibretroDLL                  m_client;
  // The DLL must outlive the memory component's borrowed core functions.
  LIBRETRO::CLibretroMemory               m_memory;
  LIBRETRO::CClientBridge                 m_clientBridge;
  LIBRETRO::CSettings                     m_settings;
  LIBRETRO::CLibretroEnvironment          m_environment;
  LIBRETRO::CButtonMapper                 m_buttonMapper;
  LIBRETRO::CControllerTopology           m_topology;
  LIBRETRO::CInputManager                 m_input;
  LIBRETRO::CCheevos                      m_cheevos;
  std::vector<LIBRETRO::CGameInfoLoader*> m_gameInfo;
  // Games whose data a core was told persists, kept until retro_deinit() returns
  std::vector<LIBRETRO::CGameInfoLoader*> m_persistentGameInfo;
  bool                                    m_gameDataPersists = false;
  // What the core was given to load, kept at least until the game is unloaded:
  // a core can hold on to it, as melonDS does to load the game again on reset
  retro_game_info                         m_loadedGameInfo{};
  retro_game_info_ext                     m_loadedGameInfoExt{};
  std::map<std::string, ContentInfoOverride> m_contentInfoOverrides; // By lower-case extension
  bool                                    m_supportsVFS = false; // TODO
  int64_t                                 m_frameTimeLast = 0;
  int64_t                                 m_frameTimeDelta = 0;
  bool                                    m_coreInitialized = false;
  bool                                    m_contentLoaded = false;
  bool                                    m_loggedFirstRun = false;
  LIBRETRO::CMissingFileWatcher           m_missingFiles; // Of the last game loaded
};
