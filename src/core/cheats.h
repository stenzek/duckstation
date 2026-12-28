// SPDX-FileCopyrightText: 2019-2024 Connor McLaughlin <stenzek@gmail.com> and contributors.
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include "types.h"

#include "common/move_only_function.h"

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

class Error;

namespace Cheats {
enum class CodeType : u8
{
  Gameshark,
  Assembly,
  Count
};

enum class CodeActivation : u8
{
  Manual,
  EndFrame,
  StartFrame,
  Count,
};

enum class FileFormat : u8
{
  Unknown,
  DuckStation,
  PCSX,
  Libretro,
  EPSXe,
  Count
};

using CodeOption = std::pair<std::string, u32>;
using CodeOptionList = std::vector<CodeOption>;

/// Metadata shared between parsed codes and code information, including setting overrides.
struct CodeMetadata
{
  // patch name => percentage, applied when the named patch is active
  using OverclockOverrideList = std::vector<std::pair<std::string, u32>>;

  std::string name;
  std::vector<std::string> required_patches;
  std::string exclusive_group;
  OverclockOverrideList override_cpu_overclock_with;
  CodeType type = CodeType::Gameshark;
  CodeActivation activation = CodeActivation::EndFrame;
  std::optional<DisplayAspectRatio> override_aspect_ratio;
  std::optional<u32> override_cpu_overclock;
  std::optional<ForceVideoTimingMode> override_video_timing;
  std::optional<CPURAMSize> override_ram_size;
  std::optional<GPUVRAMSize> override_vram_size;
  std::optional<bool> override_pgxp_cpu_mode;
  std::optional<u32> override_cdrom_max_read_speedup_cycles;
  bool disable_widescreen_rendering : 1 = false;
  bool force_pgxp_preserve_projection_precision : 1 = false;
  bool force_vsync_timeout_scaling : 1 = false;
  bool force_spu_immediate_key_on_off : 1 = false;
  bool draw_oversized_polygons : 1 = false;
  bool disallow_for_achievements : 1 = false;
  bool enable_with_pgxp : 1 = false;
  bool enable_with_pgxp_depth : 1 = false;
  bool enable_with_widescreen : 1 = false;
  bool hidden : 1 = false;
  bool requires_restart : 1 = false;
  bool has_options : 1 = false; // unused in CodeInfo

  bool HasAnySettingOverrides() const;
};

/// Contains all the information required to present a cheat code to the user.
struct CodeInfo : CodeMetadata
{
  std::string author;
  std::string description;
  std::string body;
  CodeOptionList options;
  u16 option_range_start = 0;
  u16 option_range_end = 0;
  u32 file_offset_start = 0;
  u32 file_offset_body_start = 0;
  u32 file_offset_end = 0;
  bool from_database = false;

  std::string_view GetNamePart() const;
  std::string_view GetNameParentPart() const;

  /// Returns true if the patch has a key that enables it automatically. Such patches are listed in a separate section.
  bool CanBeEnabledAutomatically() const
  {
    return (enable_with_pgxp || enable_with_pgxp_depth || enable_with_widescreen);
  }

  bool HasOptionChoices() const { return (!options.empty()); }
  bool HasOptionRange() const { return (option_range_end > option_range_start); }
  std::string_view MapOptionValueToName(u32 value) const;
  std::string_view MapOptionValueToName(const std::string_view value) const;
  u32 MapOptionNameToValue(const std::string_view opt_name) const;
};

/// Logged memory access for later reverting.
struct RollbackEntry
{
  MemoryAccessSize size : 8;
  u32 address : 24;
  u32 value;
};
using RollbackLog = std::vector<RollbackEntry>;

using CodeInfoList = std::vector<CodeInfo>;

/// Returns the internal identifier for a code type.
const char* GetTypeName(CodeType type);

/// Returns the human-readable name for a code type.
const char* GetTypeDisplayName(CodeType type);

/// Parses an internal identifier, returning the code type.
std::optional<CodeType> ParseTypeName(const std::string_view str);

/// Returns the internal identifier for a code activation.
const char* GetActivationName(CodeActivation activation);

/// Returns the human-readable name for a code activation.
const char* GetActivationDisplayName(CodeActivation activation);

/// Parses an internal identifier, returning the activation type.
std::optional<CodeActivation> ParseActivationName(const std::string_view str);

/// Returns a list of all available cheats/patches for a given game.
CodeInfoList GetCodeInfoList(const std::string_view serial, std::optional<GameHash> hash, bool cheats,
                             bool load_from_database, bool sort_by_name);

/// Returns a list of all unique prefixes/groups for a cheat list.
std::vector<std::string_view> GetCodeListUniquePrefixes(const CodeInfoList& list, bool include_empty);

/// Searches for a given code by name.
const CodeInfo* FindCodeInInfoList(const CodeInfoList& list, const std::string_view name);

/// Searches for a given code by name.
CodeInfo* FindCodeInInfoList(CodeInfoList& list, const std::string_view name);

/// Formats the given cheat code in the format that it would be saved to a file.
std::string FormatCodeForFile(const CodeInfo& code);

/// Imports all codes from the provided string.
bool ImportCodesFromString(CodeInfoList* dst, const std::string_view file_contents, FileFormat file_format,
                           bool stop_on_error, Error* error);

/// Exports codes to the given file, in DuckStation format.
bool ExportCodesToFile(std::string path, const CodeInfoList& codes, Error* error);

/// Adds, updates, or removes the specified code from the file, rewriting it. If code is null, it will be removed.
bool UpdateCodeInFile(const char* path, const std::string_view name, const CodeInfo* code, Error* error);

/// Updates or adds multiple codes to the file, rewriting it.
bool SaveCodesToFile(const char* path, const CodeInfoList& codes, Error* error);

/// Removes any .cht files for the specified game.
void RemoveAllCodes(const std::string_view serial, const std::string_view title, std::optional<GameHash> hash);

/// Validates whether a cheat code is properly formatted.
bool ValidateCodeBody(std::string_view name, CodeType type, CodeActivation activation, std::string_view body,
                      Error* error);
bool ValidateCodeBody(const CodeInfo& code, Error* error);

/// Returns the path to a new cheat/patch cht for the specified serial and hash.
std::string GetChtFilename(const std::string_view serial, std::optional<GameHash> hash, bool cheats);

/// Returns the path of the cht file on disk that the named code was loaded from, or an empty string if not found.
std::string FindChtFileContainingCode(const std::string_view serial, std::optional<GameHash> hash, bool cheats,
                                      const std::string_view name);

/// Reloads cheats and game patches. The parameters control the degree to which data is reloaded.
void ReloadCheats(bool reload_files, bool reload_enabled_list, bool reload_restart_patches, bool verbose,
                  bool verbose_if_changed, bool show_disabled_codes);

/// Reloads enabled patches for a system reset, enabling or disabling patches that require a restart.
void OnSystemReset();

/// Releases all cheat-related state.
void UnloadAll();

/// Returns true if any patches have setting overrides specified.
bool HasAnySettingOverrides();

/// Applies setting changes based on patches.
void ApplySettingOverrides();

/// Applies all currently-registered frame end cheat codes.
void ApplyFrameEndCodes();

/// Applies automatic codes which run when vblank ends.
void ApplyVBlankEndCodes();

/// Reverses all reversible codes before creating a save state.
RollbackLog ApplyOnDisableCodes();

/// Reapplies any codes reversed by ApplyOnDisableCodes() after saving a save state.
void ReapplyOnDisableCodes(const RollbackLog& rollback_list);

/// Reapplies any any codes that have restorable effects after loading a save state.
void ApplyAllOnDisableCodes();

/// Returns true if cheats are enabled in the current game's configuration.
bool AreCheatsEnabled();

/// Enumerates the names of all manually-activated codes.
bool EnumerateManualCodes(MoveOnlyFunction<bool(const std::string& name)> callback);

/// Invokes/applies the specified manually-activated code.
bool ApplyManualCode(const std::string_view name);

/// Returns the number of active patches.
u32 GetActivePatchCount();

/// Returns the number of active cheats.
u32 GetActiveCheatCount();

/// Returns true if the widescreen patch is active.
bool IsWidescreenPatchActive();

/// Unloads the cheat database from memory.
void UnloadDatabase();

// Config sections/keys to use to enable patches.
extern const char* PATCHES_CONFIG_SECTION;
extern const char* CHEATS_CONFIG_SECTION;
extern const char* PATCH_ENABLE_CONFIG_KEY;

} // namespace Cheats
