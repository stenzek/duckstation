// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "cd_image.h"

#include "common/assert.h"
#include "common/bitutils.h"
#include "common/error.h"
#include "common/file_system.h"
#include "common/log.h"
#include "common/path.h"

#include <algorithm>
#include <cerrno>
#include <map>
#include <span>
#include <unordered_map>
#include <vector>

LOG_CHANNEL(CDImage);

namespace {

enum : u32
{
  DESC_SIZE = 50,
  BLOCKCHECK_SIZE = 1024
};

class CDImagePPF : public CDImage
{
public:
  CDImagePPF();
  ~CDImagePPF() override;

  bool Open(const char* path, std::unique_ptr<CDImage> parent_image, Error* error);

  bool ReadSubChannelQ(SubChannelQ* subq, const Index& index, LBA lba_in_index) override;
  bool HasSubchannelData() const override;
  s64 GetSizeOnDisk() const override;

  std::string GetSubImageTitle(u32 index) const override;

  PrecacheResult Precache(ProgressCallback* progress, Error* error) override;

protected:
  bool ReadSectorFromIndex(void* buffer, const Index& index, LBA lba_in_index) override;

private:
  bool ReadV1Patch(std::FILE* fp, Error* error);
  bool ReadV2Patch(std::FILE* fp, Error* error);
  bool ReadV3Patch(std::FILE* fp, Error* error);
  u32 ReadFileIDDiz(std::FILE* fp, u32 version);

  bool AddPatch(u64 offset, std::span<const u8> patch, std::span<const u8> undo_data, Error* error);

  std::unique_ptr<CDImage> m_parent_image;
  std::vector<u8> m_replacement_data;
  std::unordered_map<u32, u32> m_replacement_map;
  s64 m_patch_size = 0;
  u32 m_replacement_offset = 0;
};

} // namespace

CDImagePPF::CDImagePPF() = default;

CDImagePPF::~CDImagePPF() = default;

bool CDImagePPF::Open(const char* path, std::unique_ptr<CDImage> parent_image, Error* error)
{
  auto fp = FileSystem::OpenManagedSharedCFile(path, "rb", FileSystem::FileShareMode::DenyWrite, error);
  if (!fp)
  {
    Error::AddPrefixFmt(error, "Failed to open '{}'", Path::GetFileName(path));
    return false;
  }

  m_patch_size = FileSystem::FSize64(fp.get());

  u32 magic;
  if (std::fread(&magic, sizeof(magic), 1, fp.get()) != 1)
  {
    Error::SetErrno(error, "Failed to read PPF magic: ", errno);
    return false;
  }

  // work out the offset from the start of the parent image which we need to patch
  // i.e. the two second implicit pregap on data sectors
  if (parent_image->GetTrack(1).mode != TrackMode::Audio)
    m_replacement_offset = parent_image->GetIndex(1).start_lba_on_disc;

  // copy all the stuff from the parent image
  m_path = parent_image->GetPath();
  m_is_physical_device = parent_image->IsPhysicalDevice();
  m_lba_count = parent_image->GetLBACount();
  m_tracks = parent_image->GetTracks();
  m_indices = parent_image->GetIndices();
  m_parent_image = std::move(parent_image);

  if (!Seek(1, Position{0, 0, 0})) [[unlikely]]
  {
    Error::SetStringView(error, "Failed to seek to start of disc.");
    return false;
  }

  if (magic == 0x33465050) // PPF3
    return ReadV3Patch(fp.get(), error);
  else if (magic == 0x32465050) // PPF2
    return ReadV2Patch(fp.get(), error);
  else if (magic == 0x31465050) // PPF1
    return ReadV1Patch(fp.get(), error);

  Error::SetStringFmt(error, "Unknown PPF magic {:08X}", magic);
  return false;
}

u32 CDImagePPF::ReadFileIDDiz(std::FILE* fp, u32 version)
{
  const int lenidx = (version == 2) ? 4 : 2;

  u32 magic;
  if (std::fseek(fp, -(lenidx + 4), SEEK_END) != 0 || std::fread(&magic, sizeof(magic), 1, fp) != 1) [[unlikely]]
  {
    WARNING_LOG("Failed to read diz magic");
    return 0;
  }

  if (magic != 0x5A49442E) // .DIZ
    return 0;

  u32 dlen = 0;
  if (std::fseek(fp, -lenidx, SEEK_END) != 0 || std::fread(&dlen, lenidx, 1, fp) != 1) [[unlikely]]
  {
    WARNING_LOG("Failed to read diz length");
    return 0;
  }

  if (dlen > static_cast<u32>(std::ftell(fp))) [[unlikely]]
  {
    WARNING_LOG("diz length out of range");
    return 0;
  }

  std::string fdiz;
  fdiz.resize(dlen);
  if (std::fseek(fp, -(lenidx + 16 + static_cast<int>(dlen)), SEEK_END) != 0 ||
      std::fread(fdiz.data(), 1, dlen, fp) != dlen) [[unlikely]]
  {
    WARNING_LOG("Failed to read fdiz");
    return 0;
  }

  INFO_LOG("File_Id.diz: {}", fdiz);
  return dlen;
}

bool CDImagePPF::ReadV1Patch(std::FILE* fp, Error* error)
{
  char desc[DESC_SIZE + 1] = {};
  if (std::fseek(fp, 6, SEEK_SET) != 0 || std::fread(desc, sizeof(char), DESC_SIZE, fp) != DESC_SIZE) [[unlikely]]
  {
    Error::SetErrno(error, "Failed to read description: ", errno);
    return false;
  }

  u32 filelen;
  if (std::fseek(fp, 0, SEEK_END) != 0 || (filelen = static_cast<u32>(std::ftell(fp))) == 0 || filelen < 56)
    [[unlikely]]
  {
    Error::SetErrno(error, "Invalid ppf file: ", errno);
    return false;
  }

  u32 count = filelen - 56;
  if (count == 0)
  {
    Error::SetStringView(error, "Invalid count/filelen");
    return false;
  }

  if (std::fseek(fp, 56, SEEK_SET) != 0)
  {
    Error::SetErrno(error, "Failed to seek to patch data: ", errno);
    return false;
  }

  std::vector<u8> temp;
  while (count > 0)
  {
    u32 offset;
    u8 chunk_size;
    if (std::fread(&offset, sizeof(offset), 1, fp) != 1 || std::fread(&chunk_size, sizeof(chunk_size), 1, fp) != 1)
      [[unlikely]]
    {
      Error::SetErrno(error, "Incomplete ppf: ", errno);
      return false;
    }

    temp.resize(chunk_size);
    if (std::fread(temp.data(), 1, chunk_size, fp) != chunk_size) [[unlikely]]
    {
      Error::SetErrno(error, "Failed to read patch data: ", errno);
      return false;
    }

    if (!AddPatch(offset, temp, {}, error)) [[unlikely]]
      return false;

    count -= sizeof(offset) + sizeof(chunk_size) + chunk_size;
  }

  INFO_LOG("Loaded {} replacement sectors from version 1 PPF", m_replacement_map.size());
  return true;
}

bool CDImagePPF::ReadV2Patch(std::FILE* fp, Error* error)
{
  char desc[DESC_SIZE + 1] = {};
  if (std::fseek(fp, 6, SEEK_SET) != 0 || std::fread(desc, sizeof(char), DESC_SIZE, fp) != DESC_SIZE) [[unlikely]]
  {
    Error::SetErrno(error, "Failed to read description: ", errno);
    return false;
  }

  INFO_LOG("Patch description: {}", desc);

  const u32 idlen = ReadFileIDDiz(fp, 2);

  u32 origlen;
  if (std::fseek(fp, 56, SEEK_SET) != 0 || std::fread(&origlen, sizeof(origlen), 1, fp) != 1) [[unlikely]]
  {
    Error::SetErrno(error, "Failed to read size: ", errno);
    return false;
  }

  std::vector<u8> temp;
  temp.resize(BLOCKCHECK_SIZE);
  if (std::fread(temp.data(), 1, BLOCKCHECK_SIZE, fp) != BLOCKCHECK_SIZE) [[unlikely]]
  {
    Error::SetErrno(error, "Failed to read blockcheck data: ", errno);
    return false;
  }

  // do blockcheck
  {
    u32 blockcheck_src_sector = 16 + m_replacement_offset;
    u32 blockcheck_src_offset = 32;

    std::vector<u8> src_sector(RAW_SECTOR_SIZE);
    if (m_parent_image->Seek(blockcheck_src_sector) && m_parent_image->ReadRawSector(src_sector.data(), nullptr))
    {
      if (std::memcmp(&src_sector[blockcheck_src_offset], temp.data(), BLOCKCHECK_SIZE) != 0)
        WARNING_LOG("Blockcheck failed. The patch may not apply correctly.");
    }
    else
    {
      WARNING_LOG("Failed to read blockcheck sector {}", blockcheck_src_sector);
    }
  }

  u32 filelen;
  if (std::fseek(fp, 0, SEEK_END) != 0 || (filelen = static_cast<u32>(std::ftell(fp))) == 0 || filelen < 1084)
    [[unlikely]]
  {
    Error::SetErrno(error, "Invalid ppf file: ", errno);
    return false;
  }

  u32 count = filelen - 1084;
  if (idlen > 0)
  {
    const u32 extralen = idlen + 38;
    if (count < extralen)
    {
      Error::SetStringView(error, "File is too short (diz)");
      return false;
    }

    count -= extralen;
  }

  if (count == 0)
    return false;

  if (std::fseek(fp, 1084, SEEK_SET) != 0)
    return false;

  while (count > 0)
  {
    u32 offset;
    u8 chunk_size;
    if (std::fread(&offset, sizeof(offset), 1, fp) != 1 || std::fread(&chunk_size, sizeof(chunk_size), 1, fp) != 1)
      [[unlikely]]
    {
      Error::SetErrno(error, "Incomplete ppf: ", errno);
      return false;
    }

    temp.resize(chunk_size);
    if (std::fread(temp.data(), 1, chunk_size, fp) != chunk_size) [[unlikely]]
    {
      Error::SetErrno(error, "Failed to read patch data: ", errno);
      return false;
    }

    if (!AddPatch(offset, temp, {}, error))
      return false;

    count -= sizeof(offset) + sizeof(chunk_size) + chunk_size;
  }

  INFO_LOG("Loaded {} replacement sectors from version 2 PPF", m_replacement_map.size());
  return true;
}

bool CDImagePPF::ReadV3Patch(std::FILE* fp, Error* error)
{
  char desc[DESC_SIZE + 1] = {};
  if (std::fseek(fp, 6, SEEK_SET) != 0 || std::fread(desc, sizeof(char), DESC_SIZE, fp) != DESC_SIZE)
  {
    Error::SetErrno(error, "Failed to read description: ", errno);
    return false;
  }

  INFO_LOG("Patch description: {}", desc);

  u32 idlen = ReadFileIDDiz(fp, 3);

  u8 image_type;
  u8 block_check;
  u8 undo;
  if (std::fseek(fp, 56, SEEK_SET) != 0 || std::fread(&image_type, sizeof(image_type), 1, fp) != 1 ||
      std::fread(&block_check, sizeof(block_check), 1, fp) != 1 || std::fread(&undo, sizeof(undo), 1, fp) != 1)
  {
    Error::SetErrno(error, "Failed to read headers: ", errno);
    return false;
  }

  // TODO: Blockcheck

  std::fseek(fp, 0, SEEK_END);
  u32 count = static_cast<u32>(std::ftell(fp));

  u32 seekpos = (block_check) ? 1084 : 60;
  if (seekpos >= count)
  {
    Error::SetStringView(error, "File is too short");
    return false;
  }

  count -= seekpos;
  if (idlen > 0)
  {
    const u32 extralen = idlen + 18 + 16 + 2;
    if (count < extralen)
    {
      Error::SetStringView(error, "File is too short (diz)");
      return false;
    }

    count -= extralen;
  }

  if (std::fseek(fp, seekpos, SEEK_SET) != 0)
  {
    Error::SetErrno(error, "Failed to seek to patch data: ", errno);
    return false;
  }

  std::vector<u8> temp;

  while (count > 0)
  {
    u64 offset;
    u8 chunk_size;
    if (std::fread(&offset, sizeof(offset), 1, fp) != 1 || std::fread(&chunk_size, sizeof(chunk_size), 1, fp) != 1)
    {
      Error::SetErrno(error, "Incomplete ppf: ", errno);
      return false;
    }

    // undo data is stored after patch data if present
    const size_t read_chunk_size = undo ? (static_cast<size_t>(chunk_size) * 2) : chunk_size;
    temp.resize(read_chunk_size);
    if (std::fread(temp.data(), 1, read_chunk_size, fp) != read_chunk_size)
    {
      Error::SetErrno(error, "Failed to read patch data: ", errno);
      return false;
    }

    std::span<const u8> patch_span = temp;
    std::span<const u8> undo_span;
    if (undo)
    {
      undo_span = patch_span.subspan(chunk_size, chunk_size);
      patch_span = patch_span.subspan(0, chunk_size);
    }

    if (!AddPatch(offset, patch_span, undo_span, error))
      return false;

    count -= sizeof(offset) + sizeof(chunk_size) + static_cast<u32>(read_chunk_size);
  }

  INFO_LOG("Loaded {} replacement sectors from version 3 PPF", m_replacement_map.size());
  return true;
}

bool CDImagePPF::AddPatch(u64 offset, std::span<const u8> patch, std::span<const u8> undo_data, Error* error)
{
  DEBUG_LOG("Starting applying patch{} of {} bytes at offset {}", patch.empty() ? "" : " with undo data", patch.size(),
            offset);

  DebugAssert(undo_data.empty() || patch.size() == undo_data.size());

  u32 remaining_patch_size = static_cast<u32>(patch.size());
  u32 patch_offset = 0;
  const Index* index = nullptr;
  u64 index_file_start = 0;
  while (remaining_patch_size > 0)
  {
    // Offsets are relative to the image file, i.e. all indices with stored data, in their native sector size.
    if (!index || offset < index_file_start ||
        (offset - index_file_start) >= (static_cast<u64>(index->length) * GetBytesPerSector(index->mode)))
    {
      index = nullptr;
      index_file_start = 0;
      for (u32 i = 0; i < m_parent_image->GetIndexCount(); i++)
      {
        const Index& cur_index = m_parent_image->GetIndex(i);
        // Track 1's pregap is skipped as it's not part of the file in PBP images.
        if (cur_index.file_sector_size == 0 || (cur_index.track_number == 1 && cur_index.is_pregap))
          continue;

        const u64 index_size = static_cast<u64>(cur_index.length) * GetBytesPerSector(cur_index.mode);
        if ((offset - index_file_start) < index_size)
        {
          index = &cur_index;
          break;
        }

        index_file_start += index_size;
      }

      if (!index)
      {
        WARNING_LOG("Ignoring out-of-range patch at offset {}", offset);
        return true;
      }
    }

    const u32 sector_size = GetBytesPerSector(index->mode);
    const LBA lba_in_index = static_cast<LBA>((offset - index_file_start) / sector_size);
    const u32 sector_index = index->start_lba_on_disc + lba_in_index;
    const u32 sector_offset = static_cast<u32>((offset - index_file_start) % sector_size);
    const u32 bytes_to_patch = std::min(remaining_patch_size, sector_size - sector_offset);

    auto iter = m_replacement_map.find(sector_index);
    if (iter == m_replacement_map.end())
    {
      const u32 replacement_buffer_start = static_cast<u32>(m_replacement_data.size());
      m_replacement_data.resize(m_replacement_data.size() + sector_size);
      if (!m_parent_image->ReadSectorFromIndex(&m_replacement_data[replacement_buffer_start], *index, lba_in_index))
      {
        Error::SetStringFmt(error, "Failed to read sector {} from parent image", sector_index);
        return false;
      }

      iter = m_replacement_map.emplace(sector_index, replacement_buffer_start).first;
    }

    // verify undo data, but don't reject if it doesn't match
    if (!undo_data.empty())
    {
      if (std::memcmp(&undo_data[patch_offset], &m_replacement_data[iter->second + sector_offset], bytes_to_patch) != 0)
      {
        WARNING_LOG("Original file data does not match undo data for patch at offset {} size {}", offset,
                    bytes_to_patch);
      }
    }

    // patch it!
    DEBUG_LOG("  Patching {} bytes at sector {} offset {}", bytes_to_patch, sector_index, sector_offset);
    std::memcpy(&m_replacement_data[iter->second + sector_offset], &patch[patch_offset], bytes_to_patch);
    offset += bytes_to_patch;
    patch_offset += bytes_to_patch;
    remaining_patch_size -= bytes_to_patch;
  }

  return true;
}

bool CDImagePPF::ReadSubChannelQ(SubChannelQ* subq, const Index& index, LBA lba_in_index)
{
  return m_parent_image->ReadSubChannelQ(subq, index, lba_in_index);
}

bool CDImagePPF::HasSubchannelData() const
{
  return m_parent_image->HasSubchannelData();
}

std::string CDImagePPF::GetSubImageTitle(u32 index) const
{
  // We only support a single sub-image for patched games.
  return (index == 0) ? m_parent_image->GetSubImageTitle(index) : std::string();
}

CDImage::PrecacheResult CDImagePPF::Precache(ProgressCallback* progress, Error* error)
{
  return m_parent_image->Precache(progress, error);
}

bool CDImagePPF::ReadSectorFromIndex(void* buffer, const Index& index, LBA lba_in_index)
{
  DebugAssert(index.file_index == 0);

  const u32 sector_number = index.start_lba_on_disc + lba_in_index;
  const auto it = m_replacement_map.find(sector_number);
  if (it == m_replacement_map.end())
    return m_parent_image->ReadSectorFromIndex(buffer, index, lba_in_index);

  std::memcpy(buffer, &m_replacement_data[it->second], GetBytesPerSector(index.mode));
  return true;
}

s64 CDImagePPF::GetSizeOnDisk() const
{
  return m_patch_size + m_parent_image->GetSizeOnDisk();
}

std::unique_ptr<CDImage> CDImage::OverlayPPFPatch(const char* path, std::unique_ptr<CDImage> parent_image, Error* error)
{
  std::unique_ptr<CDImagePPF> ppf_image = std::make_unique<CDImagePPF>();
  if (!ppf_image->Open(path, std::move(parent_image), error))
    return {};

  return ppf_image;
}
