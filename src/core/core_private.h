// SPDX-FileCopyrightText: 2019-2025 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include "core.h"

class Error;
class SettingsAccessor;

namespace Core {

/// Based on the current configuration, determines what the data directory is.
bool SetCriticalFolders(Error* error);

/// Returns the path to the configuration file.
/// We split this out so it can be retrieved by the host for error message purposes,
/// and so that regtest can override with no-config.
std::string GetBaseSettingsPath();

/// Loads the configuration file.
bool InitializeBaseSettingsLayer(std::string settings_path, Error* error);

/// Saves the configuration file.
bool SaveBaseSettingsLayer(Error* error);

/// Restores default settings.
void SetDefaultSettings(bool host, bool system, bool controller, bool ignore_user_prefs);

/// Sets the game settings layer. Called by System when the game changes.
void SetGameSettingsLayer(SettingsInterface* sif, std::unique_lock<Threading::Mutex>& lock);

/// Sets the input profile settings layer. Called by System when the game changes.
void SetInputSettingsLayer(SettingsInterface* sif, std::unique_lock<Threading::Mutex>& lock);

/// Performs mandatory hardware checks.
bool PerformEarlyHardwareChecks(Error* error);

/// Called on process startup, as early as possible.
bool ProcessStartup(Error* error);

/// Called on process shutdown.
void ProcessShutdown();

/// Called on CPU thread initialization.
bool CoreThreadInitialize(Error* error);

/// Called on CPU thread shutdown.
void CoreThreadShutdown();

/// Called to poll input when the session is not running.
void IdleUpdate();

/// Called when the application moves to or from the background (loses or gains focus).
void OnApplicationBackgroundStateChanged(bool in_background);

} // namespace Core

namespace Host {

/// Visits host-specific settings, for restoring defaults and copying to game settings.
void SerializeSettings(SettingsAccessor& intf);

/// Called when settings have been reset.
void OnSettingsResetToDefault(bool host, bool system, bool controller);

} // namespace Host
