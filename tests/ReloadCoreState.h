/*
 *  Copyright (C) 2026 Team Kodi (https://kodi.tv)
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE.md for more information.
 */

#pragma once

#include <cstdint>
#include <libretro.h>

struct ReloadCoreState
{
  bool hardware{};
  bool ready{};
  unsigned resets{};
  unsigned destroys{};
  unsigned destroysAfterUnload{};
  unsigned frames{};
  unsigned preframeSizeQueries{};
  unsigned restores{};
  uintptr_t resetFramebuffer{};
  retro_hw_context_type contextType{RETRO_HW_CONTEXT_OPENGL};
  bool growGeometry{};
  uintptr_t geometryFramebuffer{};
  bool memoryLoad{};
  bool probeBeforeLoad{};
  bool softwareAfterFailure{};
  unsigned failedLoads{};
  unsigned loadAttempts{};
  unsigned memoryAttempts{};
  bool contentOverride{};
  bool contentOverrideAccepted{};
  bool gameInfoExtMatches{};
  const char* expectedDirectory{"/games"};
  bool persistentDataAtDeinit{};
  bool emitFailureFrame{};
  unsigned failedCallbacks{};
  bool memoryMaps{};
  bool publishLoadMap{};
  bool replaceMapOnRun{};
  bool invalidMapOnRun{};
  unsigned memoryMapCalls{};
  unsigned acceptedMemoryMaps{};
  unsigned rejectedMemoryMaps{};
  unsigned runtimeReplacements{};
  unsigned memoryBuffer{};
  unsigned memoryQueriesAfterUnload{};
  unsigned initializations{};
  unsigned deinitializations{};
  unsigned unloads{};
  bool deinitializedWithContent{};
  bool audioThread{};
  bool audioCallback{};
  bool audioCallbackAtStart{};
  bool failAfterAudioCallback{};
  bool audioEnabled{};
  unsigned audioDisables{};
  unsigned audioDisablesAfterUnload{};
  bool keepGameInfo{};
  bool resetFoundGameInfo{};
  bool shutdownOnRun{};
  bool messageOnRun{};
  retro_input_state_t inputState{};
  const char* libraryName{"Reload test"};
};
