/*
 *  Copyright (C) 2015-2021 Team Kodi (https://kodi.tv)
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE.md for more information.
 */

#include "InputManager.h"
#include "ControllerTopology.h"
#include "InputDefinitions.h"
#include "LibretroDevice.h"
#include "LibretroDeviceInput.h"
#include "libretro/ClientBridge.h"
#include "libretro-common/libretro.h"
#include "libretro/LibretroEnvironment.h"
#include "libretro/LibretroTranslator.h"
#include "log/Log.h"

#include <algorithm>
#include <sstream>

using namespace LIBRETRO;

#define PORT_MAX_COUNT  32 // Large enough

CInputManager& CInputManager::Get(void)
{
  static CInputManager _instance;
  return _instance;
}

libretro_device_caps_t CInputManager::GetDeviceCaps(void) const
{
  return 1 << RETRO_DEVICE_JOYPAD   |
         1 << RETRO_DEVICE_MOUSE    |
         1 << RETRO_DEVICE_KEYBOARD |
         1 << RETRO_DEVICE_LIGHTGUN |
         1 << RETRO_DEVICE_ANALOG   |
         1 << RETRO_DEVICE_POINTER;
}

void CInputManager::SetControllerLayouts(const std::vector<kodi::addon::GameControllerLayout>& controllers)
{
  m_controllerLayouts.clear();

  for (const auto &controller : controllers)
  {
    m_controllerLayouts[controller.controller_id].reset(new CControllerLayout(controller));
  }
}

bool CInputManager::EnableKeyboard(const std::string &controllerId)
{
  std::unique_lock<std::recursive_mutex> lock(m_mutex);

  bool bSuccess = false;

  if (!CControllerTopology::GetInstance().SetDevice(GAME_PORT_KEYBOARD, controllerId))
  {
    esyslog("Error: Keyboard \"%s\" not supported", controllerId.c_str());
  }
  else
  {
    DevicePtr device(new CLibretroDevice(controllerId));
    m_keyboard = std::move(device);
    bSuccess = true;
  }

  return bSuccess;
}

void CInputManager::DisableKeyboard()
{
  std::unique_lock<std::recursive_mutex> lock(m_mutex);

  CControllerTopology::GetInstance().RemoveDevice(GAME_PORT_KEYBOARD);
  m_keyboard.reset();
}

bool CInputManager::EnableMouse(const std::string &controllerId)
{
  std::unique_lock<std::recursive_mutex> lock(m_mutex);

  bool bSuccess = false;

  if (!CControllerTopology::GetInstance().SetDevice(GAME_PORT_MOUSE, controllerId))
  {
    esyslog("Error: Mouse \"%s\" not supported", controllerId.c_str());
  }
  else
  {
    DevicePtr device(new CLibretroDevice(controllerId));
    m_mouse = std::move(device);
    bSuccess = true;
  }

  return bSuccess;
}

void CInputManager::DisableMouse()
{
  std::unique_lock<std::recursive_mutex> lock(m_mutex);

  CControllerTopology::GetInstance().RemoveDevice(GAME_PORT_MOUSE);
  m_mouse.reset();
}

libretro_device_t CInputManager::ConnectController(const std::string &address, const std::string &controllerId)
{
  std::unique_lock<std::recursive_mutex> lock(m_mutex);

  unsigned int deviceType = RETRO_DEVICE_NONE; // Unmasked device type

  const int port = GetPortIndex(address);
  if (port < 0)
  {
    esyslog("Failed to connect controller, invalid port address: %s", address.c_str());
  }
  else if (!controllerId.empty())
  {
    auto it = m_controllerLayouts.find(controllerId);
    if (it != m_controllerLayouts.end())
    {
      const CControllerLayout &controller = *it->second;

      const bool bProvidesInput = controller.ProvidesInput();

      if (!CControllerTopology::GetInstance().SetController(address, controllerId, bProvidesInput))
      {
        esyslog("Error: Controller port \"%s\" (libretro port %d) does not accept %s",
            address.c_str(), port, controllerId.c_str());
      }
      else
      {
        DevicePtr device(new CLibretroDevice(controllerId));

        // Check topology for type/subclass override
        libretro_device_t typeOverride = CControllerTopology::GetInstance().TypeOverride(address, controllerId);
        libretro_subclass_t subclassOverride = CControllerTopology::GetInstance().SubclassOverride(address, controllerId);

        if (typeOverride != RETRO_DEVICE_NONE)
          device->SetType(typeOverride);
        if (subclassOverride != RETRO_SUBCLASS_NONE)
          device->SetSubclass(subclassOverride);

        // Calculate type value to send to libretro
        if (device->Subclass() != RETRO_SUBCLASS_NONE)
          deviceType = RETRO_DEVICE_SUBCLASS(device->Type(), device->Subclass());
        else
          deviceType = device->Type();

        if (port >= static_cast<int>(m_controllers.size()))
          m_controllers.resize(port + 1);

        m_controllers[port] = std::move(device);
      }
    }
  }

  return deviceType;
}

bool CInputManager::DisconnectController(const std::string &address)
{
  std::unique_lock<std::recursive_mutex> lock(m_mutex);

  bool bSuccess = false;

  const int port = GetPortIndex(address);
  if (port < 0)
  {
    esyslog("Failed to disconnect controller, invalid port address: %s", address.c_str());
  }
  else
  {
    CControllerTopology::GetInstance().RemoveController(address);

    if (port < static_cast<int>(m_controllers.size()))
      m_controllers[port].reset();

    bSuccess = true;
  }

  return bSuccess;
}

int CInputManager::GetPortIndex(const std::string &address) const
{
  return CControllerTopology::GetInstance().GetPortIndex(address);
}

bool CInputManager::GetConnectionPortIndex(const std::string &address, int& connectionPort) const
{
  return CControllerTopology::GetInstance().GetConnectionPortIndex(address, connectionPort);
}

std::string CInputManager::GetAddress(unsigned int port) const
{
  return CControllerTopology::GetInstance().GetAddress(port);
}

bool CInputManager::IsKeyboard(const std::string& portAddress) const
{
  return portAddress == KEYBOARD_PORT_ADDRESS;
}

bool CInputManager::IsMouse(const std::string& portAddress) const
{
  return portAddress == MOUSE_PORT_ADDRESS;
}

libretro_device_t CInputManager::GetDeviceType(const std::string &address) const
{
  std::unique_lock<std::recursive_mutex> lock(m_mutex);

  libretro_device_t deviceType = RETRO_DEVICE_NONE;

  int port = GetPortIndex(address);
  if (0 <= port && port < static_cast<int>(m_controllers.size()))
  {
    const DevicePtr &device = m_controllers[port];

    if (device)
    {
      libretro_subclass_t subclass = device->Subclass();

      if (subclass == RETRO_SUBCLASS_NONE)
        deviceType = device->Type();
      else
        deviceType = RETRO_DEVICE_SUBCLASS(device->Type(), subclass);
    }
  }

  return deviceType;
}

void CInputManager::ClosePorts(void)
{
  std::unique_lock<std::recursive_mutex> lock(m_mutex);

  m_controllers.clear();
}

void CInputManager::EnableAnalogSensors(unsigned int port, bool bEnabled)
{
  // TODO
}

bool CInputManager::InputEvent(const game_input_event& event)
{
  std::unique_lock<std::recursive_mutex> lock(m_mutex);

  std::string controllerId = event.controller_id != nullptr ? event.controller_id : "";
  std::string feature = event.feature_name != nullptr ? event.feature_name : "";

#if defined(HAVE_GAME_MOTION_API)
  // Motion comes from the controller as a whole, not from one of its features
  if (controllerId.empty() || (feature.empty() && event.type != GAME_INPUT_EVENT_MOTION))
#else
  if (controllerId.empty() || feature.empty())
#endif
    return false;

  bool bHandled = false;

  switch (event.port_type)
  {
  case GAME_PORT_KEYBOARD:
  {
    if (m_keyboard)
      bHandled |= m_keyboard->Input().InputEvent(event);

    break;
  }
  case GAME_PORT_MOUSE:
  {
    if (m_mouse)
      bHandled = m_mouse->Input().InputEvent(event);

    break;
  }
  case GAME_PORT_CONTROLLER:
  {
    std::string portAddress = event.port_address != nullptr ? event.port_address : "";
    int port = GetPortIndex(portAddress);

    if (0 <= port && port < PORT_MAX_COUNT)
    {
      // Resize devices if necessary
      if (port >= static_cast<int>(m_controllers.size()))
        m_controllers.resize(port + 1);

      if (m_controllers[port])
        bHandled = m_controllers[port]->Input().InputEvent(event);
      else
        esyslog("Event from controller %s sent to port with no device!",
            event.controller_id != nullptr ? event.controller_id : "");
    }

    break;
  }
  default:
    break;
  }

  return bHandled;
}

void CInputManager::LogInputDescriptors(const retro_input_descriptor* descriptors) const
{
  dsyslog("Libretro input bindings:");
  dsyslog("------------------------------------------------------------");

  for (const retro_input_descriptor* descriptor = descriptors;
      descriptor != nullptr && descriptor->description != nullptr && !std::string(descriptor->description).empty();
      descriptor++)
  {
    std::string component = LibretroTranslator::GetComponentName(descriptor->device, descriptor->index, descriptor->id);

    if (component.empty())
    {
      dsyslog("Port: %u, Device: %s, Feature: %s, Description: %s",
          descriptor->port,
          LibretroTranslator::GetDeviceName(descriptor->device).c_str(),
          LibretroTranslator::GetFeatureName(descriptor->device, descriptor->index, descriptor->id),
          descriptor->description ? descriptor->description : "");
    }
    else
    {
      dsyslog("Port: %u, Device: %s, Feature: %s, Component: %s, Description: %s",
          descriptor->port,
          LibretroTranslator::GetDeviceName(descriptor->device).c_str(),
          LibretroTranslator::GetFeatureName(descriptor->device, descriptor->index, descriptor->id),
          component.c_str(),
          descriptor->description ? descriptor->description : "");
    }
  }

  dsyslog("------------------------------------------------------------");
}

std::string CInputManager::ControllerID(unsigned int port) const
{
  std::unique_lock<std::recursive_mutex> lock(m_mutex);

  std::string controllerId;

  if (port < m_controllers.size())
  {
    const DevicePtr &device = m_controllers[port];
    if (device)
      controllerId = device->ControllerID();
  }

  return controllerId;
}

bool CInputManager::ButtonState(libretro_device_t device, unsigned int port, unsigned int buttonIndex) const
{
  std::unique_lock<std::recursive_mutex> lock(m_mutex);

  bool bState = false;

  switch (device)
  {
  case RETRO_DEVICE_KEYBOARD:
  {
    if (m_keyboard)
      bState = m_keyboard->Input().ButtonState(buttonIndex);

    break;
  }
  case RETRO_DEVICE_MOUSE:
  {
    if (m_mouse)
    {
      bState = m_mouse->Input().ButtonState(buttonIndex);
      break;
    }

    // Fall through to controller ports
  }
  default:
  {
    if (port < m_controllers.size())
    {
      const DevicePtr &controller = m_controllers[port];
      if (controller)
      {
        const bool isMouseRequest = device == RETRO_DEVICE_MOUSE;
        const bool isMouseController = controller->Type() == RETRO_DEVICE_MOUSE;

        // Mouse and joypad button IDs overlap
        if (isMouseRequest == isMouseController)
          bState = controller->Input().ButtonState(buttonIndex);
      }
    }

    break;
  }
  }

  return bState;
}

float CInputManager::AnalogButtonState(unsigned int port, unsigned int buttonIndex) const
{
  std::unique_lock<std::recursive_mutex> lock(m_mutex);

  float state = 0.0f;

  if (port < m_controllers.size())
  {
    const DevicePtr &device = m_controllers[port];
    if (device)
      state = device->Input().AnalogButtonState(buttonIndex);
  }

  return state;
}

int CInputManager::DeltaX(libretro_device_t device, unsigned int port)
{
  std::unique_lock<std::recursive_mutex> lock(m_mutex);

  int deltaX = 0;

  if (device == RETRO_DEVICE_MOUSE && m_mouse)
  {
    deltaX = m_mouse->Input().RelativePointerDeltaX();
  }
  else if (port < m_controllers.size())
  {
    const DevicePtr &device = m_controllers[port];
    if (device)
      deltaX = device->Input().RelativePointerDeltaX();
  }

  return deltaX;
}

int CInputManager::DeltaY(libretro_device_t device, unsigned int port)
{
  std::unique_lock<std::recursive_mutex> lock(m_mutex);

  int deltaY = 0;

  if (device == RETRO_DEVICE_MOUSE && m_mouse)
  {
    deltaY = m_mouse->Input().RelativePointerDeltaY();
  }
  else if (port < m_controllers.size())
  {
    const DevicePtr &device = m_controllers[port];
    if (device)
      deltaY = device->Input().RelativePointerDeltaY();
  }

  return deltaY;
}

bool CInputManager::AnalogStickState(unsigned int port, unsigned int analogStickIndex, float& x, float& y) const
{
  std::unique_lock<std::recursive_mutex> lock(m_mutex);

  bool bSuccess = false;

  if (port < m_controllers.size())
  {
    const DevicePtr &device = m_controllers[port];
    if (device)
      bSuccess = device->Input().AnalogStickState(analogStickIndex, x, y);
  }

  return bSuccess;
}

bool CInputManager::AbsolutePointerState(unsigned int port, unsigned int pointerIndex, float& x, float& y) const
{
  std::unique_lock<std::recursive_mutex> lock(m_mutex);

  bool bSuccess = false;

  if (port < m_controllers.size())
  {
    const DevicePtr &device = m_controllers[port];
    if (device)
      bSuccess = device->Input().AbsolutePointerState(pointerIndex, x, y);
  }

  return bSuccess;
}

bool CInputManager::AccelerometerState(unsigned int port, float& x, float& y, float& z) const
{
  std::unique_lock<std::recursive_mutex> lock(m_mutex);

  bool bSuccess = false;

  if (port < m_controllers.size())
  {
    const DevicePtr &device = m_controllers[port];
    if (device)
      bSuccess = device->Input().AccelerometerState(x, y, z);
  }

  return bSuccess;
}

#if defined(HAVE_GAME_MOTION_API)
bool CInputManager::MotionState(unsigned int port, game_motion_event& motion) const
{
  std::unique_lock<std::recursive_mutex> lock(m_mutex);

  bool bSuccess = false;

  if (port < m_controllers.size())
  {
    const DevicePtr &device = m_controllers[port];
    if (device)
      bSuccess = device->Input().MotionState(motion);
  }

  return bSuccess;
}
#endif

bool CInputManager::HasMotionProfile(unsigned int port) const
{
  std::unique_lock<std::recursive_mutex> lock(m_mutex);

  // The controller connected there, or before one is, those the port takes
  std::vector<std::string> controllerIds;
  if (port < m_controllers.size() && m_controllers[port])
    controllerIds.push_back(m_controllers[port]->ControllerID());
  else
    controllerIds = CControllerTopology::GetInstance().AcceptedControllers(port);

  for (const auto& controllerId : controllerIds)
  {
    auto it = m_controllerLayouts.find(controllerId);
    if (it != m_controllerLayouts.end() && it->second->HasMotionSensor())
      return true;
  }

  return false;
}

void CInputManager::SetControllerInfo(const retro_controller_info* info)
{
  if (info == nullptr)
    return;

  dsyslog("Libretro controller info:");
  dsyslog("------------------------------------------------------------");

  for (unsigned int port = 0; info[port].types != nullptr || info[port].num_types != 0; port++)
  {
    if (info[port].types == nullptr || info[port].num_types == 0)
      continue;

    dsyslog("Port: %u", port);

    for (unsigned int i = 0; i < info[port].num_types; i++)
    {
      const retro_controller_description& type = info[port].types[i];

      libretro_device_t baseType = type.id & RETRO_DEVICE_MASK;

      std::string description = type.desc ? type.desc : "";

      if (type.id & ~RETRO_DEVICE_MASK)
      {
        libretro_subclass_t subclass = (type.id >> RETRO_DEVICE_TYPE_SHIFT) - 1;
        dsyslog("  Device: %s, Subclass: %u, Description: \"%s\"",
            LibretroTranslator::GetDeviceName(baseType).c_str(), subclass, description.c_str());
      }
      else
      {
        dsyslog("  Device: %s, Description: \"%s\"",
            LibretroTranslator::GetDeviceName(baseType).c_str(), description.c_str());
      }
    }
  }

  dsyslog("------------------------------------------------------------");
}
