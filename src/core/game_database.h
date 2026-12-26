// SPDX-FileCopyrightText: 2019-2024 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include "types.h"

#include "util/cd_image_hasher.h"

#include "common/packed_optional.h"
#include "common/small_string.h"

#include <bitset>
#include <string>
#include <string_view>
#include <vector>

class CDImage;
class Error;
class ProgressCallback;

struct Settings;

namespace GameDatabase {
enum class CompatibilityRating : u8
{
  Unknown = 0,
  DoesntBoot = 1,
  CrashesInIntro = 2,
  CrashesInGame = 3,
  GraphicalAudioIssues = 4,
  NoIssues = 5,
  Count,
};

enum class Trait : u32
{
  ForceInterpreter,
  ForceSoftwareRenderer,
  ForceSoftwareRendererForReadbacks,
  ForceRoundUpscaledTextureCoordinates,
  ForceShaderBlending,
  ForceFullTrueColor,
  ForceDeinterlacing,
  ForceFullBoot,
  DisableAutoAnalogMode,
  DisableMultitap,
  DisableFastForwardMemoryCardAccess,
  DisableFastForwardLoading,
  DisableCDROMReadSpeedup,
  DisableCDROMSeekSpeedup,
  DisableCDROMSpeedupOnMDEC,
  DisableTrueColor,
  DisableFullTrueColor,
  DisableUpscaling,
  DisableTextureFiltering,
  DisableSpriteTextureFiltering,
  DisableScaledDithering,
  DisableScaledInterlacing,
  DisableAllBordersCrop,
  DisableWidescreen,
  DisablePGXP,
  DisablePGXPCulling,
  DisablePGXPTextureCorrection,
  DisablePGXPColorCorrection,
  DisablePGXPDepthBuffer,
  DisablePGXPOn2DPolygons,
  ForcePGXPVertexCache,
  ForcePGXPCPUMode,
  ForceRecompilerICache,
  ForceCDROMSubQSkew,
  IsLibCryptProtected,
  DisableUpscaledDirectTextures,
  FilterFramebufferUploads,
  ForceMidFrameScanout,
  ResetSPUOnGameStart,
  ForceSoftwareTextureCache,

  MaxCount
};

enum class Language : u8
{
  Catalan,
  Chinese,
  Czech,
  Danish,
  Dutch,
  English,
  Finnish,
  French,
  German,
  Greek,
  Hebrew,
  Iranian,
  Italian,
  Japanese,
  Korean,
  Norwegian,
  Polish,
  Portuguese,
  Russian,
  Spanish,
  Swedish,
  Turkish,
  MaxCount,
};

struct DiscSetEntry;

struct Entry
{
  static constexpr u16 SUPPORTS_MULTITAP_BIT = (1u << static_cast<u8>(ControllerType::Count));

  std::string_view serial;                       ///< Official serial of the game, e.g. "SLUS-00001".
  std::string_view title;                        ///< Official title of the game.
  std::string_view sort_title;                   ///< Title used for sorting in game lists.
  std::string_view localized_title;              ///< Title in the native language, if available.
  std::string_view save_title;                   ///< Title used for per-game memory cards.
  std::string_view genre;                        ///< Genre of the game.
  std::string_view developer;                    ///< Developer of the game.
  std::string_view publisher;                    ///< Publisher of the game.
  std::string_view compatibility_version_tested; ///< Version of the application the game was tested with.
  std::string_view compatibility_comments;       ///< Comments about the game's compatibility.
  const DiscSetEntry* disc_set;                  ///< Pointer to the disc set entry, if applicable.
  u64 release_date;                              ///< Number of seconds since Epoch.
  u8 min_players;                                ///< Minimum number of players supported.
  u8 max_players;                                ///< Maximum number of players supported.
  u8 min_blocks;                                 ///< Minimum number of blocks the game uses.
  u8 max_blocks;                                 ///< Maximum number of blocks the game uses.
  u16 supported_controllers;                     ///< Bitfield of supported controllers.
  CompatibilityRating compatibility;             ///< Compatibility rating of the game.

  std::bitset<static_cast<size_t>(Trait::MaxCount)> traits{};         ///< Traits for the game.
  std::bitset<static_cast<size_t>(Language::MaxCount)> languages{};   ///< Languages supported by the game.
  u32 override_mask = 0;                              ///< Bitmask of which of the settings overrides below are present.
  PackedOptional<s16, 0> display_active_start_offset; ///< Display active start offset override.
  PackedOptional<s16, 1> display_active_end_offset;   ///< Display active end offset override.
  PackedOptional<s8, 2> display_line_start_offset;    ///< Display line start offset override.
  PackedOptional<s8, 3> display_line_end_offset;      ///< Display line end offset override.
  PackedOptional<DisplayCropMode, 4> display_crop_mode;                   ///< Display crop mode override.
  PackedOptional<DisplayDeinterlacingMode, 5> display_deinterlacing_mode; ///< Display deinterlacing mode override.
  PackedOptional<GPULineDetectMode, 6> gpu_line_detect_mode;              ///< GPU line detect mode override.
  PackedOptional<u8, 7> cpu_overclock;                                    ///< CPU overclock percentage override.
  PackedOptional<bool, 8> gpu_pgxp_preserve_proj_fp;     ///< GPU PGXP preserve projection precision override.
  PackedOptional<u32, 9> dma_max_slice_ticks;            ///< DMA max slice ticks override.
  PackedOptional<u32, 10> dma_halt_ticks;                ///< DMA halt ticks override.
  PackedOptional<u32, 11> cdrom_max_seek_speedup_cycles; ///< CD-ROM max seek speedup cycles override.
  PackedOptional<u32, 12> cdrom_max_read_speedup_cycles; ///< CD-ROM max read speedup cycles override.
  PackedOptional<u32, 13> gpu_max_run_ahead;             ///< GPU max runahead override.
  PackedOptional<u16, 14> gpu_filter_framebuffer_uploads_minimum_width;  ///< Filtered upload width override.
  PackedOptional<u16, 15> gpu_filter_framebuffer_uploads_minimum_height; ///< Filtered upload height override.
  PackedOptional<float, 16> gpu_pgxp_tolerance;                          ///< GPU PGXP tolerance override.
  PackedOptional<float, 17> gpu_pgxp_depth_threshold;                    ///< GPU PGXP depth threshold override.
  PackedOptional<float, 18> gpu_pgxp_depth_bias;                         ///< GPU PGXP depth bias override.
  PackedOptional<GPUPGXPDepthNormalizationMode, 19>
    gpu_pgxp_normalize_depth; ///< GPU PGXP depth normalization override.
  PackedOptional<u16, 20> sio_max_link_latency; ///< Highest link cable latency the game works with, in microseconds.

  /// Checks if a trait is present.
  ALWAYS_INLINE bool HasTrait(Trait trait) const { return traits[static_cast<int>(trait)]; }

  /// Checks if a language is present.
  ALWAYS_INLINE bool HasLanguage(Language language) const { return languages.test(static_cast<size_t>(language)); }

  /// Checks if any language is present.
  ALWAYS_INLINE bool HasAnyLanguage() const { return languages.any(); }

  /// Returns the flag for the game's language if it only has one, and it is not English. Otherwise the region.
  std::string_view GetLanguageFlagName(DiscRegion region) const;

  /// Returns a comma-separated list of language names.
  SmallString GetLanguagesString() const;

  /// Returns the title that should be displayed for this game.
  std::string_view GetDisplayTitle(bool localized) const;

  /// Returns the sort name if present, otherwise the title.
  std::string_view GetSortTitle() const;

  /// Returns the name to use when creating memory cards for this game.
  std::string_view GetSaveTitle() const;

  /// Returns true if we are the first disc in a disc set.
  bool IsFirstDiscInSet() const;

  /// Applies any settings overrides to the given settings object.
  void ApplySettings(Settings& settings, bool display_osd_messages) const;

  /// Generates a compatibility report in markdown format.
  std::string GenerateCompatibilityReport() const;
};

struct DiscSetEntry
{
  std::string_view title;                ///< Name of the disc set.
  std::string_view sort_title;           ///< Sort name of the disc set.
  std::string_view localized_title;      ///< Localized name of the disc set.
  std::string_view save_title;           ///< Name used for per-game memory cards.
  std::vector<std::string_view> serials; ///< Serials of all discs in the set.

  /// Returns the title that should be displayed for this game.
  std::string_view GetDisplayTitle(bool localized) const;

  /// Returns the sort name if present, otherwise the title.
  std::string_view GetSortTitle() const;

  /// Returns the name to use when creating memory cards for this game.
  std::string_view GetSaveTitle() const;

  /// Returns the first serial in the set.
  std::string_view GetFirstSerial() const;

  /// Returns the index of the specified serial.
  std::optional<size_t> GetDiscIndex(std::string_view serial) const;
};

const Entry* GetEntryForDisc(CDImage* image);
const Entry* GetEntryForGameDetails(const std::string& id, u64 hash);
const Entry* GetEntryForSerial(std::string_view serial);
const DiscSetEntry* GetDiscSetForSaveTitle(std::string_view save_title);
std::string GetSerialForDisc(CDImage* image);
std::string GetSerialForPath(const char* path);

const char* GetTraitName(Trait trait);
const char* GetTraitDisplayName(Trait trait);

const char* GetCompatibilityRatingName(CompatibilityRating rating);
const char* GetCompatibilityRatingDisplayName(CompatibilityRating rating);

const char* GetLanguageName(Language language);
std::optional<Language> ParseLanguageName(std::string_view str);
TinyString GetLanguageFlagResourceName(std::string_view language_name);

struct TrackVerificationResult
{
  CDImageHasher::TrackHashes track_hashes;
  std::vector<bool> track_matches;
  std::vector<bool> track_size_matches; // always false if the image is not known
  u32 expected_track_count; // zero if the image is not known
  std::string summary;
  std::string serial;
};

bool VerifyImage(CDImage* image, std::string_view expected_serial, TrackVerificationResult* result,
                 ProgressCallback* progress, Error* error);
std::string GetRedumpSearchURL(const CDImageHasher::Hash& hash, std::string_view serial, bool is_known_dump);

} // namespace GameDatabase
