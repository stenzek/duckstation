// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com> and contributors.
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "cd_image.h"

#include "common/bcdutils.h"
#include "common/error.h"
#include "common/file_system.h"
#include "common/log.h"
#include "common/path.h"

#include <fmt/format.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

LOG_CHANNEL(CDImage);

namespace {

static constexpr size_t PBP_HEADER_OFFSET_COUNT = 8u;
static constexpr size_t TOC_NUM_ENTRIES = 102u;
static constexpr size_t BLOCK_TABLE_NUM_ENTRIES = 32256u;
static constexpr size_t DISC_TABLE_NUM_ENTRIES = 5u;
static constexpr size_t DECOMPRESSED_BLOCK_SIZE = 37632u; // 2352 bytes per sector * 16 sectors per block
static constexpr size_t SFO_TABLE_MAX_ENTRIES = 16384;    // no idea what this max is? but keep it sane
static constexpr u16 SFO_DATA_TYPE_STRING = 0x0204;       // null-terminated UTF-8 character string
static constexpr u16 SFO_DATA_TYPE_U32 = 0x0404;
static constexpr u32 PGD_MAGIC = 0x44475000u; // "\0PGD", indicates an encrypted file

#pragma pack(push, 1)

struct PBPHeader
{
  u8 magic[4]; // "\0PBP"
  u32 version;

  union
  {
    u32 offsets[PBP_HEADER_OFFSET_COUNT];

    struct
    {
      u32 param_sfo_offset; // 0x00000028
      u32 icon0_png_offset;
      u32 icon1_png_offset;
      u32 pic0_png_offset;
      u32 pic1_png_offset;
      u32 snd0_at3_offset;
      u32 data_psp_offset;
      u32 data_psar_offset;
    };
  };
};
static_assert(sizeof(PBPHeader) == 0x28);

struct SFOHeader
{
  u8 magic[4]; // "\0PSF"
  u32 version;
  u32 key_table_offset;  // Relative to start of SFOHeader, 0x000000A4 expected
  u32 data_table_offset; // Relative to start of SFOHeader, 0x00000100 expected
  u32 num_table_entries; // 0x00000009
};
static_assert(sizeof(SFOHeader) == 0x14);

struct SFOIndexTableEntry
{
  u16 key_offset; // Relative to key_table_offset
  u16 data_type;
  u32 data_size;       // Size of actual data in bytes
  u32 data_total_size; // Size of data field in bytes, data_total_size >= data_size
  u32 data_offset;     // Relative to data_table_offset
};
static_assert(sizeof(SFOIndexTableEntry) == 0x10);

struct BlockTableEntry
{
  u32 offset;
  u16 size;
  u16 marker;
  u8 checksum[0x10];
  u64 padding;
};
static_assert(sizeof(BlockTableEntry) == 0x20);

struct TOCEntry
{
  struct Timecode
  {
    u8 m;
    u8 s;
    u8 f;

    ALWAYS_INLINE bool IsValid() const { return (IsValidPackedBCD(m) && IsValidPackedBCD(s) && IsValidPackedBCD(f)); }
  };

  u8 type;
  u8 unknown;
  u8 point;
  Timecode pregap_start;
  u8 zero;
  Timecode userdata_start;
};
static_assert(sizeof(TOCEntry) == 0x0A);

#pragma pack(pop)

class CDImagePBP final : public CDImage
{
public:
  CDImagePBP() = default;
  ~CDImagePBP() override;

  bool Open(const char* path, Error* error);

  s64 GetSizeOnDisk() const override;

  bool HasSubImages() const override;
  u32 GetSubImageCount() const override;
  u32 GetCurrentSubImage() const override;
  bool SwitchSubImage(u32 index, Error* error) override;
  std::string GetSubImageTitle(u32 index) const override;

protected:
  bool ReadSectorFromIndex(void* buffer, const Index& index, LBA lba_in_index) override;

private:
  struct BlockInfo
  {
    // Offset from start of file, probably should be u64, but the offset in the file is only 32-bit...
    u32 offset;
    u32 size;
  };

  // Reads exactly size bytes from an absolute file offset.
  bool ReadFromFile(void* data, size_t size, s64 offset, const char* what, Error* error);

  bool LoadSFO(u32 sfo_offset, Error* error);
  bool LoadDiscOffsets(u32 psar_offset, Error* error);

  bool DecompressBlock(const BlockInfo& block_info, Error* error);

  bool OpenDisc(u32 index, Error* error);

  FileSystem::ManagedCFilePtr m_file;

  // Absolute offsets and sizes of blocks in m_file
  std::vector<BlockInfo> m_blockinfo_table;

  u32 m_current_disc = 0;
  u32 m_current_block = static_cast<u32>(-1);
  std::array<u8, DECOMPRESSED_BLOCK_SIZE> m_decompressed_block;

  std::string m_title;

  // Absolute offsets to ISO headers, one for each number of disc in the file.
  std::vector<u32> m_iso_header_offsets;

  std::vector<u8> m_compressed_block;

  z_stream m_inflate_stream = {};
};
} // namespace

CDImagePBP::~CDImagePBP()
{
  inflateEnd(&m_inflate_stream);
}

bool CDImagePBP::ReadFromFile(void* data, size_t size, s64 offset, const char* what, Error* error)
{
  if (!FileSystem::FSeek64(m_file.get(), offset, SEEK_SET, error))
  {
    Error::AddPrefixFmt(error, "Failed to seek to {}: ", what);
    return false;
  }

  if (std::fread(data, 1, size, m_file.get()) != size)
  {
    if (std::feof(m_file.get()))
      Error::SetStringView(error, "Unexpected end of file");
    else
      Error::SetErrno(error, "fread() failed: ", errno);
    Error::AddPrefixFmt(error, "Failed to read {}: ", what);
    return false;
  }

  return true;
}

bool CDImagePBP::LoadSFO(u32 sfo_offset, Error* error)
{
  SFOHeader header;
  if (!ReadFromFile(&header, sizeof(header), sfo_offset, "SFO header", error))
    return false;

  if (std::memcmp(header.magic, "\0PSF", 4) != 0)
  {
    Error::SetStringView(error, "SFO magic number mismatch");
    return false;
  }

  if (header.num_table_entries > SFO_TABLE_MAX_ENTRIES)
  {
    Error::SetStringFmt(error, "Too many SFO index table entries (has {}, maximum {})", header.num_table_entries,
                        SFO_TABLE_MAX_ENTRIES);
    return false;
  }

  std::vector<SFOIndexTableEntry> index_table(header.num_table_entries);
  if (!ReadFromFile(index_table.data(), index_table.size() * sizeof(SFOIndexTableEntry),
                    static_cast<s64>(sfo_offset) + sizeof(header), "SFO index table", error))
  {
    return false;
  }

  u32 bootable = 0;
  std::string category;

  for (const SFOIndexTableEntry& entry : index_table)
  {
    const s64 key_offset = static_cast<s64>(sfo_offset) + header.key_table_offset + entry.key_offset;
    const s64 data_offset = static_cast<s64>(sfo_offset) + header.data_table_offset + entry.data_offset;

    // Longest key we care about is BOOTABLE/CATEGORY, the null terminator is included to avoid matching prefixes.
    // There is always data following the key table, so this won't read past the end of a valid file.
    char key[9];
    if (!ReadFromFile(key, sizeof(key), key_offset, "SFO key", error))
      return false;

    if (entry.data_type == SFO_DATA_TYPE_U32 && std::memcmp(key, "BOOTABLE", sizeof("BOOTABLE")) == 0)
    {
      if (!ReadFromFile(&bootable, sizeof(bootable), data_offset, "SFO BOOTABLE value", error))
        return false;
    }
    else if (entry.data_type == SFO_DATA_TYPE_STRING)
    {
      std::string* dest;
      if (std::memcmp(key, "CATEGORY", sizeof("CATEGORY")) == 0)
        dest = &category;
      else if (std::memcmp(key, "TITLE", sizeof("TITLE")) == 0)
        dest = &m_title;
      else
        continue;

      // Titles are at most 128 bytes, don't trust the size in the file.
      char value[256] = {};
      if (!ReadFromFile(value, std::min<size_t>(entry.data_size, sizeof(value) - 1), data_offset, "SFO string value",
                        error))
      {
        return false;
      }

      *dest = value;
    }
  }

  // Since PBP files can store things that aren't PS1 CD images, make sure we're loading the right kind
  if (bootable != 1)
  {
    Error::SetStringView(error, "Missing or invalid BOOTABLE value");
    return false;
  }
  else if (category != "ME")
  {
    Error::SetStringView(error, "Missing or invalid CATEGORY value");
    return false;
  }

  return true;
}

bool CDImagePBP::LoadDiscOffsets(u32 psar_offset, Error* error)
{
  // Check "PSTITLEIMG000000" for multi-disc
  char data_psar_magic[16];
  if (!ReadFromFile(data_psar_magic, sizeof(data_psar_magic), psar_offset, "PSAR magic", error))
    return false;

  if (std::memcmp(data_psar_magic, "PSTITLEIMG000000", 16) != 0) // Not a multi-disc header?
  {
    m_iso_header_offsets.push_back(psar_offset);
    return true;
  }

  // For multi-disc, the five disc offsets are located at data_psar_offset + 0x200. Non-present discs have an offset of
  // zero. There are also some disc hashes, a serial (from one of the discs, but used as an identifier for the entire
  // "title image" header), and some other offsets, but we don't really need to check those.
  u32 disc_table[DISC_TABLE_NUM_ENTRIES];
  if (!ReadFromFile(disc_table, sizeof(disc_table), static_cast<s64>(psar_offset) + 0x200, "disc table", error))
  {
    return false;
  }

  // Ignore encrypted files
  if (disc_table[0] == PGD_MAGIC)
  {
    Error::SetStringView(error, "Encrypted PBP images are not supported");
    return false;
  }

  // Convert relative offsets to absolute offsets for available discs
  for (const u32 disc_offset : disc_table)
  {
    if (disc_offset == 0)
      break;

    m_iso_header_offsets.push_back(psar_offset + disc_offset);
  }

  if (m_iso_header_offsets.empty())
  {
    Error::SetStringView(error, "No discs found in multi-disc PBP file");
    return false;
  }

  return true;
}

bool CDImagePBP::Open(const char* path, Error* error)
{
  m_file = FileSystem::OpenManagedSharedCFile(path, "rb", FileSystem::FileShareMode::DenyWrite, error);
  if (!m_file)
  {
    Error::AddPrefixFmt(error, "Failed to open '{}': ", Path::GetFileName(path));
    return false;
  }

  m_path = path;

  PBPHeader pbp_header;
  if (!ReadFromFile(&pbp_header, sizeof(pbp_header), 0, "PBP header", error))
    return false;

  if (std::memcmp(pbp_header.magic, "\0PBP", 4) != 0)
  {
    Error::SetStringView(error, "PBP magic number mismatch");
    return false;
  }

  if (!LoadSFO(pbp_header.param_sfo_offset, error))
    return false;

  if (!LoadDiscOffsets(pbp_header.data_psar_offset, error))
    return false;

  if (const int ret = inflateInit2(&m_inflate_stream, -MAX_WBITS); ret != Z_OK)
  {
    Error::SetStringFmt(error, "Failed to initialize zlib decompression stream: {}", ret);
    return false;
  }

  // Default to first disc for now
  return OpenDisc(0, error);
}

bool CDImagePBP::OpenDisc(u32 index, Error* error)
{
  if (index >= m_iso_header_offsets.size())
  {
    Error::SetStringFmt(error, "File does not contain disc {}", index + 1);
    return false;
  }

  // Don't modify any members until everything has been validated, so that the current disc is still usable on failure.
  const u32 iso_header_start = m_iso_header_offsets[index];
  const s64 iso_header_offset = iso_header_start;

  char iso_header_magic[12];
  if (!ReadFromFile(iso_header_magic, sizeof(iso_header_magic), iso_header_offset, "ISO header magic", error))
    return false;

  if (std::memcmp(iso_header_magic, "PSISOIMG0000", 12) != 0)
  {
    Error::SetStringView(error, "ISO header magic number mismatch");
    return false;
  }

  // Ignore encrypted files
  u32 pgd_magic;
  if (!ReadFromFile(&pgd_magic, sizeof(pgd_magic), iso_header_offset + 0x400, "PGD magic", error))
    return false;

  if (pgd_magic == PGD_MAGIC)
  {
    Error::SetStringView(error, "Encrypted PBP images are not supported");
    return false;
  }

  // Read in the TOC
  std::array<TOCEntry, TOC_NUM_ENTRIES> toc;
  if (!ReadFromFile(toc.data(), sizeof(toc), iso_header_offset + 0x800, "TOC", error))
    return false;

  // For homebrew EBOOTs, the audio track table doesn't exist, and the data track block table will point to compressed
  // blocks for both data and audio.
  u32 iso_offset;
  if (!ReadFromFile(&iso_offset, sizeof(iso_offset), iso_header_offset + 0xBFC, "ISO offset", error))
    return false;

  // Generate block info table
  std::vector<BlockTableEntry> block_table(BLOCK_TABLE_NUM_ENTRIES);
  if (!ReadFromFile(block_table.data(), block_table.size() * sizeof(BlockTableEntry), iso_header_offset + 0x4000,
                    "block table", error))
  {
    return false;
  }

  // Only store absolute file offset into a BlockInfo if this is a valid block.
  std::vector<BlockInfo> blockinfo_table;
  blockinfo_table.reserve(block_table.size());
  for (const BlockTableEntry& bte : block_table)
    blockinfo_table.push_back({(bte.size != 0) ? (iso_header_start + iso_offset + bte.offset) : 0, bte.size});

  // iso_header_start + 0x12D4, 0x12D6, 0x12D8 supposedly contain data on block size, num clusters, and num blocks.
  // Might be useful for error checking, but probably not that important as of now.

  // Ignore track types for first three TOC entries, these don't seem to be consistent.
  // Check that the points are valid. Not sure what toc[0].userdata_start.s encodes on homebrew EBOOTs though?
  if (toc[0].point != 0xA0 || toc[1].point != 0xA1 || toc[2].point != 0xA2)
  {
    Error::SetStringView(error, "Invalid points on information tracks");
    return false;
  }
  else if (!toc[0].userdata_start.IsValid() || !toc[1].userdata_start.IsValid() || !toc[2].userdata_start.IsValid())
  {
    Error::SetStringView(error, "Invalid BCD in TOC entry 0/1/2");
    return false;
  }

  const u8 first_track = PackedBCDToBinary(toc[0].userdata_start.m);
  const u8 last_track = PackedBCDToBinary(toc[1].userdata_start.m);
  const LBA sectors_on_file =
    Position::FromBCD(toc[2].userdata_start.m, toc[2].userdata_start.s, toc[2].userdata_start.f).ToLBA();

  if (first_track != 1 || last_track < first_track)
  {
    Error::SetStringView(error, "Invalid starting track number or track count");
    return false;
  }

  // We assume that the pregap for the data track (track 1) is not on file, but pregaps for any additional tracks are in
  // the file. Homebrew tools seem to create 2 second pregaps for audio tracks, even when the audio track has a pregap
  // that isn't 2 seconds long. We don't have a good way to validate this, and have to assume that the TOC is giving us
  // the correct pregap lengths...

  std::vector<Track> tracks;
  std::vector<Index> indices;
  LBA lba_count = sectors_on_file;
  LBA track1_pregap_frames = 0;
  for (u32 curr_track = 1; curr_track <= last_track; curr_track++)
  {
    // Load in all the user stuff to m_tracks and m_indices
    const TOCEntry& t = toc[static_cast<size_t>(curr_track) + 2];
    const bool is_first_track = (curr_track == 1);

    // Some images have a garbage pregap start for track 1, which is handled below.
    if (!IsValidPackedBCD(t.point) || !t.userdata_start.IsValid() || (!is_first_track && !t.pregap_start.IsValid()))
    {
      Error::SetStringFmt(error, "Invalid BCD in TOC entry {}", curr_track + 2);
      return false;
    }

    const u8 track_num = PackedBCDToBinary(t.point);
    if (track_num != curr_track)
      WARNING_LOG("Mismatched TOC track number, expected {} but got {}", curr_track, track_num);

    const bool is_audio_track = (t.type == 0x01);
    const bool is_last_track = (curr_track == last_track);
    const TrackMode track_mode = (is_audio_track ? TrackMode::Audio : TrackMode::Mode2Raw);
    const u32 track_sector_size = GetBytesPerSector(track_mode);

    SubChannelQ::Control track_control = {};
    track_control.data = !is_audio_track;

    LBA pregap_start = Position::FromBCD(t.pregap_start.m, t.pregap_start.s, t.pregap_start.f).ToLBA();
    LBA userdata_start = Position::FromBCD(t.userdata_start.m, t.userdata_start.s, t.userdata_start.f).ToLBA();
    LBA pregap_frames;

    if (userdata_start < pregap_start)
    {
      if (!is_first_track || is_audio_track)
      {
        Error::SetStringFmt(error, "Invalid TOC entry at index {}, user data ({}) should not start before pregap ({})",
                            curr_track, userdata_start, pregap_start);
        return false;
      }

      WARNING_LOG(
        "Invalid TOC entry at index {}, user data ({}) should not start before pregap ({}), assuming not in file.",
        curr_track, userdata_start, pregap_start);
      pregap_start = 0;
      pregap_frames = userdata_start;
    }
    else
    {
      pregap_frames = userdata_start - pregap_start;
      if (is_first_track)
        lba_count += pregap_frames;
    }

    if (is_first_track)
      track1_pregap_frames = pregap_frames;

    // Zero sector size means not on file, reads return silence.
    const u32 pregap_sector_size = is_first_track ? 0 : track_sector_size;

    Index pregap_index = {};
    pregap_index.file_offset =
      is_first_track ? 0 : (static_cast<u64>(pregap_start - track1_pregap_frames) * pregap_sector_size);
    pregap_index.file_index = 0;
    pregap_index.file_sector_size = pregap_sector_size;
    pregap_index.start_lba_on_disc = pregap_start;
    pregap_index.track_number = curr_track;
    pregap_index.index_number = 0;
    pregap_index.start_lba_in_track = static_cast<LBA>(-static_cast<s32>(pregap_frames));
    pregap_index.length = pregap_frames;
    pregap_index.mode = track_mode;
    pregap_index.submode = CDImage::SubchannelMode::None;
    pregap_index.control.bits = track_control.bits;
    pregap_index.is_pregap = true;

    indices.push_back(pregap_index);

    Index userdata_index = {};
    userdata_index.file_offset = static_cast<u64>(userdata_start - track1_pregap_frames) * track_sector_size;
    userdata_index.file_index = 0;
    userdata_index.file_sector_size = track_sector_size;
    userdata_index.start_lba_on_disc = userdata_start;
    userdata_index.track_number = curr_track;
    userdata_index.index_number = 1;
    userdata_index.start_lba_in_track = 0;
    userdata_index.mode = track_mode;
    userdata_index.submode = CDImage::SubchannelMode::None;
    userdata_index.control.bits = track_control.bits;
    userdata_index.is_pregap = false;

    if (is_last_track)
    {
      if (userdata_start >= lba_count)
      {
        Error::SetStringFmt(error, "Last user data index on disc for TOC entry {} should not be 0 or less in length",
                            curr_track);
        return false;
      }
      userdata_index.length = lba_count - userdata_start;
    }
    else
    {
      const TOCEntry& next_track = toc[static_cast<size_t>(curr_track) + 3];
      if (!IsValidPackedBCD(next_track.point) || !next_track.pregap_start.IsValid())
      {
        Error::SetStringFmt(error, "Invalid BCD in TOC entry {}", curr_track + 3);
        return false;
      }

      const LBA next_track_start =
        Position::FromBCD(next_track.pregap_start.m, next_track.pregap_start.s, next_track.pregap_start.f).ToLBA();
      const u8 next_track_num = PackedBCDToBinary(next_track.point);

      if (next_track_num != curr_track + 1 || next_track_start < userdata_start)
      {
        Error::SetStringFmt(error, "Unable to calculate user data index length for TOC entry {}", curr_track);
        return false;
      }

      userdata_index.length = next_track_start - userdata_start;
    }

    indices.push_back(userdata_index);

    tracks.push_back(Track{curr_track, userdata_start, 2 * curr_track - 1, pregap_index.length + userdata_index.length,
                           track_mode, SubchannelMode::None, track_control});
  }

  // Everything is valid, so switch over to the new disc.
  ClearTOC();
  m_lba_count = lba_count;
  m_tracks = std::move(tracks);
  m_indices = std::move(indices);
  AddLeadOutIndex();

  m_blockinfo_table = std::move(blockinfo_table);
  m_current_block = static_cast<u32>(-1);
  m_current_disc = index;

  // Indices are contiguous through to the lead-out, so this can't fail.
  return Seek(m_tracks.front().start_lba);
}

bool CDImagePBP::DecompressBlock(const BlockInfo& block_info, Error* error)
{
  // Compression level 0 has compressed size == decompressed size.
  if (block_info.size == m_decompressed_block.size())
    return ReadFromFile(m_decompressed_block.data(), m_decompressed_block.size(), block_info.offset, "block", error);

  m_compressed_block.resize(block_info.size);
  if (!ReadFromFile(m_compressed_block.data(), m_compressed_block.size(), block_info.offset, "block", error))
    return false;

  m_inflate_stream.next_in = m_compressed_block.data();
  m_inflate_stream.avail_in = static_cast<uInt>(m_compressed_block.size());
  m_inflate_stream.next_out = m_decompressed_block.data();
  m_inflate_stream.avail_out = static_cast<uInt>(m_decompressed_block.size());

  int err = inflateReset(&m_inflate_stream);
  if (err == Z_OK)
    err = inflate(&m_inflate_stream, Z_FINISH);
  if (err != Z_STREAM_END) [[unlikely]]
  {
    Error::SetStringFmt(error, "Inflate error {}", err);
    return false;
  }

  // Don't leave data from the previous block behind if this one is short.
  std::memset(m_inflate_stream.next_out, 0, m_inflate_stream.avail_out);
  return true;
}

bool CDImagePBP::ReadSectorFromIndex(void* buffer, const Index& index, LBA lba_in_index)
{
  const u32 offset_in_file = static_cast<u32>(index.file_offset) + (lba_in_index * index.file_sector_size);
  const u32 offset_in_block = offset_in_file % DECOMPRESSED_BLOCK_SIZE;
  const u32 requested_block = offset_in_file / DECOMPRESSED_BLOCK_SIZE;

  if (requested_block >= m_blockinfo_table.size()) [[unlikely]]
  {
    ERROR_LOG("Invalid block {} requested", requested_block);
    return false;
  }

  const BlockInfo& bi = m_blockinfo_table[requested_block];
  if (bi.size == 0) [[unlikely]]
  {
    ERROR_LOG("Requested block {} has size 0", requested_block);
    return false;
  }

  if (m_current_block != requested_block)
  {
    Error error;
    if (!DecompressBlock(bi, &error)) [[unlikely]]
    {
      // Buffer may have been partially overwritten.
      ERROR_LOG("Failed to decompress block {}: {}", requested_block, error.GetDescription());
      m_current_block = static_cast<u32>(-1);
      return false;
    }

    m_current_block = requested_block;
  }

  std::memcpy(buffer, &m_decompressed_block[offset_in_block], RAW_SECTOR_SIZE);
  return true;
}

bool CDImagePBP::HasSubImages() const
{
  return m_iso_header_offsets.size() > 1;
}

u32 CDImagePBP::GetSubImageCount() const
{
  return static_cast<u32>(m_iso_header_offsets.size());
}

u32 CDImagePBP::GetCurrentSubImage() const
{
  return m_current_disc;
}

bool CDImagePBP::SwitchSubImage(u32 index, Error* error)
{
  return OpenDisc(index, error);
}

std::string CDImagePBP::GetSubImageTitle(u32 index) const
{
  std::string ret;

  if (!m_title.empty())
    ret = fmt::format("{} (Disc {})", m_title, index + 1);

  return ret;
}

s64 CDImagePBP::GetSizeOnDisk() const
{
  return FileSystem::FSize64(m_file.get());
}

std::unique_ptr<CDImage> CDImage::OpenPBPImage(const char* path, Error* error)
{
  std::unique_ptr<CDImagePBP> image = std::make_unique<CDImagePBP>();
  if (!image->Open(path, error))
    return {};

  return image;
}
