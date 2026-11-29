// SPDX-FileCopyrightText: 2019-2025 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include "types.h"

#include "common/small_string.h"

#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace Threading {
class Mutex;
}

class SettingsInterface;

namespace Core {

// Base setting retrieval, bypasses layers.
std::string GetBaseStringSettingValue(const char* section, const char* key, std::string_view default_value = {});
SmallString GetBaseSmallStringSettingValue(const char* section, const char* key, std::string_view default_value = {});
TinyString GetBaseTinyStringSettingValue(const char* section, const char* key, std::string_view default_value = {});
bool GetBaseBoolSettingValue(const char* section, const char* key, bool default_value = false);
s32 GetBaseIntSettingValue(const char* section, const char* key, s32 default_value = 0);
u32 GetBaseUIntSettingValue(const char* section, const char* key, u32 default_value = 0);
float GetBaseFloatSettingValue(const char* section, const char* key, float default_value = 0.0f);
double GetBaseDoubleSettingValue(const char* section, const char* key, double default_value = 0.0);
std::vector<std::string> GetBaseStringListSetting(const char* section, const char* key);

// Allows the emucore to write settings back to the frontend. Use with care.
// You should call CommitBaseSettingChanges() if you directly write to the layer (i.e. not these functions), or it may
// not be written to disk.
void SetBaseBoolSettingValue(const char* section, const char* key, bool value);
void SetBaseIntSettingValue(const char* section, const char* key, s32 value);
void SetBaseUIntSettingValue(const char* section, const char* key, u32 value);
void SetBaseFloatSettingValue(const char* section, const char* key, float value);
void SetBaseStringSettingValue(const char* section, const char* key, const char* value);
void SetBaseStringListSettingValue(const char* section, const char* key, const std::vector<std::string>& values);
bool AddValueToBaseStringListSetting(const char* section, const char* key, const char* value);
bool RemoveValueFromBaseStringListSetting(const char* section, const char* key, const char* value);
bool ContainsBaseSettingValue(const char* section, const char* key);
void DeleteBaseSettingValue(const char* section, const char* key);

// Settings access, thread-safe.
std::string GetStringSettingValue(const char* section, const char* key, std::string_view default_value = {});
SmallString GetSmallStringSettingValue(const char* section, const char* key, std::string_view default_value = {});
TinyString GetTinyStringSettingValue(const char* section, const char* key, std::string_view default_value = {});
bool GetBoolSettingValue(const char* section, const char* key, bool default_value = false);
int GetIntSettingValue(const char* section, const char* key, s32 default_value = 0);
u32 GetUIntSettingValue(const char* section, const char* key, u32 default_value = 0);
float GetFloatSettingValue(const char* section, const char* key, float default_value = 0.0f);
double GetDoubleSettingValue(const char* section, const char* key, double default_value = 0.0);
std::vector<std::string> GetStringListSetting(const char* section, const char* key);

/// Direct access to settings interface. Must hold the lock when calling GetSettingsInterface() and while using it.
std::unique_lock<Threading::Mutex> GetSettingsLock();
SettingsInterface* GetSettingsInterface();

/// Retrieves the base settings layer. Must call with lock held.
SettingsInterface* GetBaseSettingsLayer();

/// Copies settings which are present in src to dst, and removes those which are not. Settings which can't be
/// overridden by games are left untouched. Post-processing and media capture settings are only copied if requested.
void CopyGlobalSettings(SettingsInterface& dst, const SettingsInterface& src, bool copy_post_processing,
                        bool copy_media_capture);

/// Retrieves the game settings layer, if present. Must call with lock held.
SettingsInterface* GetGameSettingsLayer();

/// Retrieves the input settings layer, if present. Must call with lock held.
SettingsInterface* GetInputSettingsLayer();

/// Returns the number of seconds since the process started.
float GetProcessUptime();

} // namespace Core
