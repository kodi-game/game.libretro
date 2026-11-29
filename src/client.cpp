/*
 *  Copyright (C) 2014-2021 Team Kodi (https://kodi.tv)
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE.md for more information.
 */

#include "audio/microphone/FrontendMicrophone.h"
#include "cheevos/Cheevos.h"
#include "cheevos/CheevosEnvironment.h"
#include "input/ButtonMapper.h"
#include "input/ControllerTopology.h"
#include "input/InputManager.h"
#include "libretro-common/libretro.h"
#include "libretro/LibretroEnvironment.h"
#include "log/Log.h"
#include "log/LogAddon.h"
#include "video/vulkan/IVulkanBridge.h"
#include "GameInfoLoader.h"

#include "client.h"

#include <kodi/tools/StringUtils.h>

#include <set>
#include <string>
#include <type_traits>
#include <vector>

using namespace LIBRETRO;

#define GAME_CLIENT_NAME_UNKNOWN      "Unknown libretro core"
#define GAME_CLIENT_VERSION_UNKNOWN   "0.0.0"

namespace
{
// LibretroCore() arrived in game API 8.2.1, and Kodi 22 RC1 has 8.2.0
template<typename Instance>
std::string GetLibretroCore(const Instance& instance)
{
  if constexpr (requires { instance.LibretroCore(); })
    return instance.LibretroCore();
  else
    return "";
}

// ReportMissingFile() and GAME_ERROR_MISSING_FILES arrived in game API 8.3.0
template<typename Instance>
GAME_ERROR ReportMissingFileToKodi(Instance& instance, const std::string& file)
{
  if constexpr (requires { instance.ReportMissingFile(file); })
  {
    instance.ReportMissingFile(file);
    // Named through a type that depends on Instance, so older headers without it still compile
    using Error = std::conditional_t<true, GAME_ERROR, Instance>;
    return Error::GAME_ERROR_MISSING_FILES;
  }
  else
    return GAME_ERROR_FAILED;
}
} // namespace

void SAFE_DELETE_GAME_INFO(std::vector<CGameInfoLoader*>& vec)
{
  for (std::vector<CGameInfoLoader*>::iterator it = vec.begin(); it != vec.end(); ++it)
    delete *it;
  vec.clear();
}

CGameLibRetro::CGameLibRetro()
{
}

CGameLibRetro::~CGameLibRetro()
{
  /* TODO
  m_clientBridge.AudioEnable(false);
  */

  CInputManager::Get().ClosePorts();

  // Drain rc_client callbacks and destroy derived RAM pointers while the core
  // is still alive, including destruction without an explicit UnloadGame().
  if (m_contentLoaded)
    UnloadGame();
  else
    CCheevos::Get().Deinitialize();

  // The next instance may be another core. Not done in Deinitialize(), which
  // also runs as each game starts, after Create() named this one.
  CCheevos::Get().SetCoreIdentity("", "", "");

  CLibretroEnvironment::Get().CloseStreams();
  if (m_coreInitialized)
    m_client.retro_deinit();
  m_memory.Deinitialize();

  CControllerTopology::GetInstance().Clear();

  CLibretroEnvironment::Get().Deinitialize();
  CCheevosEnvironment::Get().Deinitialize();

  CLog::Get().SetType(SYS_LOG_TYPE_CONSOLE);

  SAFE_DELETE_GAME_INFO(m_gameInfo);
  SAFE_DELETE_GAME_INFO(m_persistentGameInfo);
}

ADDON_STATUS CGameLibRetro::Create()
{
  try
  {
    std::string dllPath = GameClientDllPath();
    if (dllPath.empty())
      throw ADDON_STATUS_UNKNOWN;

    CLog::Get().SetType(SYS_LOG_TYPE_ADDON);

    if (!m_client.Load(dllPath))
    {
      esyslog("Failed to load %s", dllPath.c_str());
      throw ADDON_STATUS_PERMANENT_FAILURE;
    }

    unsigned int version = m_client.retro_api_version();
    if (version != 1)
    {
      esyslog("Expected libretro api v1, found version %u", version);
      throw ADDON_STATUS_PERMANENT_FAILURE;
    }

    m_memory.Initialize(m_client.retro_get_memory_data, m_client.retro_get_memory_size);

    // Environment must be initialized before calling retro_init()
    CLibretroEnvironment::Get().InitializeEnvironment(this, &m_client, &m_clientBridge);
    CCheevosEnvironment::Get().Initialize();

    CButtonMapper::Get().LoadButtonMap();
    CControllerTopology::GetInstance().LoadTopology();


    m_client.retro_init();
    m_coreInitialized = true;

    CLibretroEnvironment::Get().InitializeCallbacks();

    // Log core info
    retro_system_info systemInfo = { };
    m_client.retro_get_system_info(&systemInfo);

    // VFS support is derived from need_fullpath. This property means that the
    // libretro cores requires a valid pathname. Conversely, if need_fullpath
    // is false, the core can load from memory.
    m_supportsVFS = !systemInfo.need_fullpath;

    std::string libraryName = systemInfo.library_name ? systemInfo.library_name : "";
    std::string libraryVersion = systemInfo.library_version ? systemInfo.library_version : "";
    std::string extensions = systemInfo.valid_extensions ? systemInfo.valid_extensions : "";

    // RetroAchievements is told which emulator this is
    const std::string libretroCore = GetLibretroCore(*this);
    CCheevos::Get().SetCoreIdentity(libretroCore, libraryName, libraryVersion);

    dsyslog("CORE: ----------------------------------");
    dsyslog("CORE: Library name:    %s", libraryName.c_str());
    dsyslog("CORE: Libretro core:   %s", libretroCore.c_str());
    dsyslog("CORE: Library version: %s", libraryVersion.c_str());
    dsyslog("CORE: Extensions:      %s", extensions.c_str());
    dsyslog("CORE: Supports VFS:    %s", m_supportsVFS ? "true" : "false");
    dsyslog("CORE: ----------------------------------");

    // Reject invalid properties
    std::set<std::string> coreExtensions; // TODO: Parse string from libretro API
    std::set<std::string> addonExtensions; // TODO: Convert char** to set<string>

    if (coreExtensions != addonExtensions)
    {
      std::string strAddonExtensions;// = StringUtils::Join(addonExtensions, "|"); // TODO
      esyslog("CORE: Extensions don't match addon.xml: %s", strAddonExtensions.c_str());
      throw ADDON_STATUS_PERMANENT_FAILURE;
    }

    if (SupportsVFS() != m_supportsVFS)
    {
      esyslog("CORE: VFS support doesn't match addon.xml: %s", SupportsVFS() ? "true" : "false");
      throw ADDON_STATUS_PERMANENT_FAILURE;
    }

    /* TODO
    // Initialize libretro's extended audio interface
    m_clientBridge.AudioEnable(true);
    */
  }
  catch (const ADDON_STATUS& status)
  {
    return status;
  }

  // Kodi only hands over the core's settings when they are asked for
  return ADDON_STATUS_NEED_SETTINGS;
}

ADDON_STATUS CGameLibRetro::SetSetting(const std::string& settingName, const kodi::addon::CSettingValue& settingValue)
{
  if (settingName == "" || settingValue.empty())
    return ADDON_STATUS_UNKNOWN;

  CLibretroEnvironment::Get().SetSetting(settingName, settingValue.GetString());

  return ADDON_STATUS_OK;
}

GAME_ERROR CGameLibRetro::LoadGame(const std::string& url)
{
  // Build info loader vector
  ReleaseGameInfo();

  bool bSupportsVFS = m_supportsVFS;
  bool bPersistentData = false;
  const auto contentInfoOverride = m_contentInfoOverrides.find(CGameInfoLoader::GetExtension(url));
  if (contentInfoOverride != m_contentInfoOverrides.end())
  {
    bSupportsVFS = !contentInfoOverride->second.needFullpath;
    bPersistentData = contentInfoOverride->second.persistentData;
  }
  m_gameInfo.push_back(new CGameInfoLoader(url, bSupportsVFS));

  m_missingFiles.Clear();

  bool bResult = false;

  // Try to load via memory
  if (m_gameInfo[0]->Load())
  {
    m_gameDataPersists = bPersistentData;
    m_gameInfo[0]->GetMemoryStruct(m_loadedGameInfo);
    m_gameInfo[0]->GetExtendedStruct(m_loadedGameInfo, bPersistentData, m_loadedGameInfoExt);
    bResult = LoadGameInternal(&m_loadedGameInfo);
  }

  if (!bResult)
  {
    // Fall back to loading via path
    m_gameInfo[0]->GetPathStruct(m_loadedGameInfo);
    m_gameInfo[0]->GetExtendedStruct(m_loadedGameInfo, bPersistentData, m_loadedGameInfoExt);
    bResult = LoadGameInternal(&m_loadedGameInfo);
  }

  if (bResult)
  {
    CCheevos::Get().Initialize(this, url, m_memory);
    return GAME_ERROR_NO_ERROR;
  }

  return LoadFailure();
}

GAME_ERROR CGameLibRetro::LoadGameSpecial(SPECIAL_GAME_TYPE type, const std::vector<std::string>& urls)
{
  // TODO
  return GAME_ERROR_FAILED;
  /*
  retro_system_info info = { };
  m_client.retro_get_system_info(&info);
  const bool bSupportsVFS = !info.need_fullpath;

  // Build info loader vector
  SAFE_DELETE_GAME_INFO(m_gameInfo);
  for (const auto& url : urls)
    m_gameInfo.push_back(new CGameInfoLoader(url, bSupportsVFS));

  // Try to load via memory
  std::vector<retro_game_info> infoVec;
  infoVec.resize(urls.size());
  bool bLoadFromMemory = true;
  for (unsigned int i = 0; bLoadFromMemory && i < urls.size(); i++)
    bLoadFromMemory &= m_gameInfo[i]->GetMemoryStruct(infoVec[i]);
  if (bLoadFromMemory)
  {
    if (m_client.retro_load_game_special(type, infoVec.data(), urls.size()))
      return GAME_ERROR_NO_ERROR;
  }

  // Fall back to loading by path
  for (unsigned int i = 0; i < urls.size(); i++)
    m_gameInfo[i]->GetPathStruct(infoVec[i]);
  bool result = m_client.retro_load_game_special(type, infoVec.data(), urls.size());

  return result ? GAME_ERROR_NO_ERROR : GAME_ERROR_FAILED;
  */
}

GAME_ERROR CGameLibRetro::LoadStandalone()
{
  ReleaseGameInfo();
  m_missingFiles.Clear();
  return LoadGameInternal(nullptr) ? GAME_ERROR_NO_ERROR : LoadFailure();
}

bool CGameLibRetro::LoadGameInternal(const retro_game_info* gameInfo)
{
  auto& environment = CLibretroEnvironment::Get();
  CCheevos::Get().Deinitialize();
  if (!environment.ResetLoadState())
  {
    environment.CloseStreams();
    return false;
  }
  m_memory.BeginContent();

  // A core missing its BIOS usually just fails to load, so watch what it looks for
  bool loaded;
  {
    CMissingFileWatcher::Scope watch(m_missingFiles, environment.GetSystemDirectory());
    loaded = m_client.retro_load_game(gameInfo);
  }

  if (loaded)
  {
    m_contentLoaded = true;
    return true;
  }

  environment.CloseStreams();
  m_memory.EndContent();
  return false;
}

GAME_ERROR CGameLibRetro::LoadFailure()
{
  const std::string& missingFile = m_missingFiles.MissingFile();
  if (missingFile.empty())
    return GAME_ERROR_FAILED;

  return ReportMissingFileToKodi(*this, missingFile);
}

GAME_ERROR CGameLibRetro::UnloadGame()
{
  GAME_ERROR error = GAME_ERROR_FAILED;

  CCheevos::Get().Deinitialize();
  m_client.retro_unload_game();
  VulkanBridge().GameUnloaded();
  m_contentLoaded = false;

  CLibretroEnvironment::Get().CloseStreams();
  CFrontendMicrophone::CloseAll();
  m_memory.EndContent();

  error = GAME_ERROR_NO_ERROR;

  ReleaseGameInfo();

  return error;
}

void CGameLibRetro::ReleaseGameInfo()
{
  // A core told its game data persists can use it until retro_deinit() returns,
  // even after another game is loaded
  if (m_gameDataPersists)
    m_persistentGameInfo.insert(m_persistentGameInfo.end(), m_gameInfo.begin(), m_gameInfo.end());
  else
    SAFE_DELETE_GAME_INFO(m_gameInfo);
  m_gameInfo.clear();
  m_gameDataPersists = false;
  m_loadedGameInfo = {};
  m_loadedGameInfoExt = {};
}

void CGameLibRetro::SetContentInfoOverrides(const retro_system_content_info_override* overrides)
{
  m_contentInfoOverrides.clear();
  for (; overrides->extensions != nullptr; ++overrides)
  {
    dsyslog("CORE: Content override: %s, need_fullpath %s, persistent_data %s",
            overrides->extensions, overrides->need_fullpath ? "true" : "false",
            overrides->persistent_data ? "true" : "false");

    for (std::string extension : kodi::tools::StringUtils::Split(overrides->extensions, '|'))
    {
      kodi::tools::StringUtils::ToLower(extension);
      // An extension listed more than once keeps its first override
      m_contentInfoOverrides.emplace(
          extension, ContentInfoOverride{overrides->need_fullpath, overrides->persistent_data});
    }
  }
}

const retro_game_info_ext* CGameLibRetro::GetGameInfoExt() const
{
  return m_loadedGameInfoExt.full_path != nullptr ? &m_loadedGameInfoExt : nullptr;
}

GAME_ERROR CGameLibRetro::GetGameTiming(game_system_timing& timing_info)
{
  retro_system_av_info retro_info = { };
  m_client.retro_get_system_av_info(&retro_info);

  timing_info.fps = retro_info.timing.fps;
  timing_info.sample_rate = retro_info.timing.sample_rate;

  // Report info to CLibretroEnvironment
  CLibretroEnvironment::Get().UpdateVideoGeometry(retro_info.geometry, true);
  CLibretroEnvironment::Get().VideoTiming().SetFrameRate(retro_info.timing.fps);
  CLibretroEnvironment::Get().AudioTiming().SetSampleRate(retro_info.timing.sample_rate);

  // The geometry the hardware rendering stream needs is now known, so bring the
  // core's context up before the frontend asks anything that depends on it.
  // Failing here fails the load: a core that asked for hardware rendering and
  // did not get it cannot be run, and this is the last point at which the
  // frontend will still abandon the game cleanly.
  if (!CLibretroEnvironment::Get().Video().OpenHwStream())
    return GAME_ERROR_FAILED;

  return GAME_ERROR_NO_ERROR;
}

GAME_REGION CGameLibRetro::GetRegion()
{
  return m_client.retro_get_region() == RETRO_REGION_NTSC ? GAME_REGION_NTSC : GAME_REGION_PAL;
}

GAME_ERROR CGameLibRetro::RunFrame()
{
  // Trigger the frame time callback before running the core.
  uint64_t current = m_timer.microseconds();
  int64_t delta = 0;

  if (m_frameTimeLast > 0)
    delta = current - m_frameTimeLast;

  m_frameTimeLast = current;
  m_frameTimeDelta = delta;
  m_clientBridge.FrameTime(delta);

  CLibretroEnvironment::Get().OnFrameBegin();

  // Logged once, to separate a core that is not being run at all from one that
  // runs but never presents a frame. A black picture looks the same either way.
  static bool bLoggedFirstRun = false;
  if (!bLoggedFirstRun)
  {
    bLoggedFirstRun = true;
    kodi::Log(ADDON_LOG_INFO, "Running the core's first frame");
  }

  m_client.retro_run();

  CCheevos::Get().DoFrame();

  CLibretroEnvironment::Get().OnFrameEnd();

  return GAME_ERROR_NO_ERROR;
}

#if defined(HAVE_GAME_RUNAHEAD_API)
GAME_ERROR CGameLibRetro::RunFrameSpeculative()
{
  if (CLibretroEnvironment::Get().IsSerializationIncomplete())
    return GAME_ERROR_NOT_IMPLEMENTED;

  // The frontend rolls this frame back, so achievements are left to the real
  // frames, and the core is given the real frame's time step
  m_clientBridge.FrameTime(m_frameTimeDelta);

  CLibretroEnvironment::Get().OnFrameBegin(true);

  m_client.retro_run();

  CLibretroEnvironment::Get().OnFrameEnd();

  return GAME_ERROR_NO_ERROR;
}
#endif

GAME_ERROR CGameLibRetro::Reset()
{
  m_client.retro_reset();
  CCheevos::Get().ResetRuntime();

  return GAME_ERROR_NO_ERROR;
}

GAME_ERROR CGameLibRetro::HwContextReset()
{
  if (CLibretroEnvironment::Get().Video().GetHwFramebuffer() == 0)
  {
    kodi::Log(ADDON_LOG_ERROR, "Cannot reset hardware context without a framebuffer");
    return GAME_ERROR_FAILED;
  }

  return m_clientBridge.HwContextReset();
}

GAME_ERROR CGameLibRetro::HwContextDestroy()
{
  return m_clientBridge.HwContextDestroy();
}

/*!
 * \Brief Notify a core about audio being available for writing
 *
 * This enables finer-grained audio control by allowing the frontend to
 * control when audio data is sent to the frontend.
 *
 * When this function is called, audio data should be written to the
 * frontend via the AddStreamData() Game API callback in the same thread
 * that invoked AudioAvailable().
 *
 * This extended interface is not recommended for use with emulators which
 * have highly synchronous audio.
 *
 * This function is not part of the Game API yet. It has been implemented
 * here in case a libretro core requires the extended audio interface.
 */
GAME_ERROR CGameLibRetro::AudioAvailable()
{
  return m_clientBridge.AudioAvailable();
}

bool CGameLibRetro::HasFeature(const std::string& controller_id, const std::string& feature_name)
{
  return CButtonMapper::Get().GetLibretroIndex(controller_id, feature_name) >= 0;
}

game_input_topology* CGameLibRetro::GetTopology()
{
  return CControllerTopology::GetInstance().GetTopology();
}

void CGameLibRetro::FreeTopology(game_input_topology* topology)
{
  CControllerTopology::FreeTopology(topology);
}

void CGameLibRetro::SetControllerLayouts(const std::vector<kodi::addon::GameControllerLayout>& controllers)
{
  CInputManager::Get().SetControllerLayouts(controllers);
}

bool CGameLibRetro::EnableKeyboard(bool enable, const std::string& controller_id)
{
  bool bSuccess = false;

  if (enable)
  {
    bSuccess = CInputManager::Get().EnableKeyboard(controller_id);
  }
  else
  {
    CInputManager::Get().DisableKeyboard();
    bSuccess = true;
  }

  return bSuccess;
}

bool CGameLibRetro::EnableMouse(bool enable, const std::string& controller_id)
{
  bool bSuccess = false;

  if (enable)
  {
    bSuccess = CInputManager::Get().EnableMouse(controller_id);
  }
  else
  {
    CInputManager::Get().DisableMouse();
    bSuccess = true;
  }

  return bSuccess;
}

bool CGameLibRetro::ConnectController(bool connect, const std::string& port_address, const std::string& controller_id)
{
  std::string strPortAddress(port_address);
  std::string strController;

  if (connect)
    strController = controller_id;

  int port = CInputManager::Get().GetPortIndex(strPortAddress);
  if (port < 0)
  {
    if (!CInputManager::Get().IsKeyboard(strPortAddress) && !CInputManager::Get().IsMouse(strPortAddress))
      esyslog("Failed to connect controller, invalid port address: %s", strPortAddress.c_str());
  }
  else
  {
    libretro_device_t device = RETRO_DEVICE_NONE;

    if (connect)
    {
      device = CInputManager::Get().ConnectController(strPortAddress, controller_id);
    }
    else
    {
      CInputManager::Get().DisconnectController(strPortAddress);
    }

    // Get connection port override if specified
    int connectionPort = -1;
    if (CInputManager::Get().GetConnectionPortIndex(strPortAddress, connectionPort))
      port = connectionPort;

    if (port >= 0)
    {
      dsyslog("Setting port \"%s\" (libretro port %d) to controller \"%s\" (libretro device ID %u)",
          strPortAddress.c_str(), port, strController.c_str(), device);

      m_client.retro_set_controller_port_device(port, device);
    }
    else
    {
      dsyslog("Ignoring port \"%s\" with controller \"%s\" (libretro device ID %u)",
          strPortAddress.c_str(), strController.c_str(), device);
    }

    return true;
  }

  return false;
}

bool CGameLibRetro::InputEvent(const game_input_event& event)
{
  return CInputManager::Get().InputEvent(event);
}

size_t CGameLibRetro::SerializeSize()
{
  return m_client.retro_serialize_size();
}

GAME_ERROR CGameLibRetro::Serialize(uint8_t* data, size_t size)
{
  if (data == nullptr)
    return GAME_ERROR_INVALID_PARAMETERS;

  bool result = m_client.retro_serialize(data, size);

  return result ? GAME_ERROR_NO_ERROR : GAME_ERROR_FAILED;
}

GAME_ERROR CGameLibRetro::Deserialize(const uint8_t* data, size_t size)
{
  if (data == nullptr)
    return GAME_ERROR_INVALID_PARAMETERS;

  bool result = m_client.retro_unserialize(data, size);

  return result ? GAME_ERROR_NO_ERROR : GAME_ERROR_FAILED;
}

#if defined(HAVE_GAME_RUNAHEAD_API)
GAME_ERROR CGameLibRetro::SerializeSpeculative(uint8_t* data, size_t size)
{
  CLibretroEnvironment::Get().SetRunaheadState(true);
  const GAME_ERROR error = Serialize(data, size);
  CLibretroEnvironment::Get().SetRunaheadState(false);

  return error;
}

GAME_ERROR CGameLibRetro::DeserializeSpeculative(const uint8_t* data, size_t size)
{
  CLibretroEnvironment::Get().SetRunaheadState(true);
  const GAME_ERROR error = Deserialize(data, size);
  CLibretroEnvironment::Get().SetRunaheadState(false);

  return error;
}
#endif

size_t CGameLibRetro::AchievementStateSize()
{
  return CCheevos::Get().ProgressSize();
}

GAME_ERROR CGameLibRetro::SerializeAchievements(uint8_t* data, size_t size)
{
  if (data == nullptr || size == 0)
    return GAME_ERROR_INVALID_PARAMETERS;

  // The frontend asked how much was needed and sized the buffer from the
  // answer, so a short write here means the runtime grew in between rather
  // than anything being wrong
  if (CCheevos::Get().SerializeProgress(data, size) == 0)
    return GAME_ERROR_FAILED;

  return GAME_ERROR_NO_ERROR;
}

GAME_ERROR CGameLibRetro::DeserializeAchievements(const uint8_t* data, size_t size)
{
  // An empty payload is passed on rather than refused. A savestate written
  // before this existed, or while signed out, carries no progress -- but the
  // runtime still has to be told the machine state jumped, or the hit counts
  // it holds for the abandoned timeline would survive the restore and could
  // fire a trigger the player never earned. DeserializeProgress() resets on
  // an empty buffer for exactly that reason.
  if (!CCheevos::Get().DeserializeProgress(data, size))
    return GAME_ERROR_FAILED;

  return GAME_ERROR_NO_ERROR;
}

GAME_ERROR CGameLibRetro::CheatReset()
{
  m_client.retro_cheat_reset();

  return GAME_ERROR_NO_ERROR;
}

GAME_ERROR CGameLibRetro::GetMemory(GAME_MEMORY type, uint8_t*& data, size_t& size)
{
  m_memory.GetMemory(type, data, size);

  return GAME_ERROR_NO_ERROR;
}

GAME_ERROR CGameLibRetro::SetCheat(unsigned int index, bool enabled, const std::string& code)
{
  // Refused here as well as in the frontend: this is the last point before the
  // core, and RetroAchievements forbids cheats in hardcore
  if (CCheevos::Get().IsHardcoreEnabled())
  {
    kodi::Log(ADDON_LOG_INFO, "Refusing to set a cheat in hardcore mode");
    return GAME_ERROR_REJECTED;
  }

  m_client.retro_cheat_set(index, enabled, code.c_str());

  return GAME_ERROR_NO_ERROR;
}

GAME_ERROR CGameLibRetro::SetRetroAchievementsCredentials(const std::string& username, const std::string& token)
{
  CCheevos::Get().SetCredentials(username, token);
  return GAME_ERROR_NO_ERROR;
}

GAME_ERROR CGameLibRetro::RCSetHardcoreEnabled(bool enabled)
{
  return CCheevos::Get().SetHardcoreEnabled(enabled) ? GAME_ERROR_NO_ERROR : GAME_ERROR_REJECTED;
}

GAME_ERROR CGameLibRetro::RCSetEncoreModeEnabled(bool enabled)
{
  CCheevos::Get().SetEncoreModeEnabled(enabled);
  return GAME_ERROR_NO_ERROR;
}

#if defined(HAVE_GAME_RC_ACHIEVEMENT_SETS)
GAME_ERROR CGameLibRetro::RCSetAchievementSetEnabled(unsigned int setId, bool enabled)
{
  return CCheevos::Get().SetAchievementSetEnabled(setId, enabled) ? GAME_ERROR_NO_ERROR
                                                                  : GAME_ERROR_INVALID_PARAMETERS;
}
#endif

GAME_ERROR CGameLibRetro::ActivateAchievement(unsigned cheevo_id, const std::string& memAddrExpression)
{
  return GAME_ERROR_NOT_IMPLEMENTED;
}

GAME_ERROR CGameLibRetro::GetCheevoUrlId(const std::function<void(const std::string& achievementUrl, unsigned int cheevoId)>& callback)
{
  return GAME_ERROR_NOT_IMPLEMENTED;
}

bool CGameLibRetro::GetEjectState()
{
  return m_clientBridge.GetEjectState();
}

GAME_ERROR CGameLibRetro::SetEjectState(bool ejected)
{
  return m_clientBridge.SetEjectState(ejected);
}

unsigned int CGameLibRetro::GetImageIndex()
{
  return m_clientBridge.GetImageIndex();
}

GAME_ERROR CGameLibRetro::SetImageIndex(unsigned int imageIndex)
{
  return m_clientBridge.SetImageIndex(imageIndex);
}

unsigned int CGameLibRetro::GetImageCount()
{
  return m_clientBridge.GetImageCount();
}

GAME_ERROR CGameLibRetro::AddImageIndex()
{
  return m_clientBridge.AddImageIndex();
}

GAME_ERROR CGameLibRetro::ReplaceImageIndex(unsigned int imageIndex, const std::string& filePath)
{
  return m_clientBridge.ReplaceImageIndex(imageIndex, filePath);
}

GAME_ERROR CGameLibRetro::RemoveImageIndex(unsigned int imageIndex)
{
  return m_clientBridge.RemoveImageIndex(imageIndex);
}

GAME_ERROR CGameLibRetro::SetInitialImage(unsigned int imageIndex, const std::string& filePath)
{
  return m_clientBridge.SetInitialImage(imageIndex, filePath);
}

std::string CGameLibRetro::GetImagePath(unsigned int imageIndex)
{
  return m_clientBridge.GetImagePath(imageIndex);
}

std::string CGameLibRetro::GetImageLabel(unsigned int imageIndex)
{
  return m_clientBridge.GetImageLabel(imageIndex);
}

ADDONCREATOR(CGameLibRetro)
