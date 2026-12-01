// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#include "disctool.h"

#include "core/cdrom.inl"

#include "util/wav_reader_writer.h"

#include "common/error.h"
#include "common/path.h"
#include "common/progress_callback.h"
#include "common/string_util.h"

#include "fmt/format.h"

#include <algorithm>
#include <cstring>
#include <map>

namespace DiscTool {

namespace {

struct XAStream
{
  WAVWriter writer;
  std::array<s32, 4> last_samples = {};
  CDROM::XASubHeader::Codinginfo codinginfo = {};
  u32 index = 0;
};

} // namespace

static u32 DecodeXASector(std::span<const u8, CDImage::RAW_SECTOR_SIZE> sector,
                          CDROM::XASubHeader::Codinginfo codinginfo, s32* last_samples,
                          std::span<s16, CDROM::XA_ADPCM_SAMPLES_PER_SECTOR_4BIT> samples);
static bool WriteCDDA(const Args& args, Disc& disc, u32 lsn, u32 count, const std::string& path, Error* error);
static bool XACommand(const Args& args, Error* error);
static bool CDDACommand(const Args& args, Error* error);

static constexpr std::array s_xa_options = {
  Option{"-out", "dir", "output directory, defaults to the current directory"},
  Option{"-start", "sector", "first sector, when a file is not used"},
  Option{"-count", "n", "number of sectors, when a file is not used"},
  Option{"-file", "n", "only decode this file number"},
  Option{"-channel", "n", "only decode this channel number"},
  FORCE_OPTION,
};
static constexpr std::array s_cdda_options = {
  Option{"-out", "dir", "output directory, defaults to the current directory"},
  Option{"-track", "n", "only write this track"},
  FORCE_OPTION,
};

static constexpr Command s_audio_commands[] = {
  {"xa", "<image> [file]", "Converts XA-ADPCM audio to WAV, at the original sample rate", 1, 2, s_xa_options,
   &XACommand},
  {"cdda", "<image> [file]", "Converts audio tracks, or a file in an audio track, to WAV", 1, 2, s_cdda_options,
   &CDDACommand},
};

const std::span<const Command> g_audio_commands = s_audio_commands;

} // namespace DiscTool

u32 DiscTool::DecodeXASector(std::span<const u8, CDImage::RAW_SECTOR_SIZE> sector,
                             CDROM::XASubHeader::Codinginfo codinginfo, s32* last_samples,
                             std::span<s16, CDROM::XA_ADPCM_SAMPLES_PER_SECTOR_4BIT> samples)
{
  const u8* const data = &sector[CDImage::SECTOR_SYNC_SIZE + CDImage::MODE2_HEADER_SIZE];
  if (codinginfo.Is8BitADPCM())
  {
    if (codinginfo.IsStereo())
      CDROM::DecodeXAADPCMChunks<true, true>(data, samples.data(), last_samples);
    else
      CDROM::DecodeXAADPCMChunks<false, true>(data, samples.data(), last_samples);
  }
  else
  {
    if (codinginfo.IsStereo())
      CDROM::DecodeXAADPCMChunks<true, false>(data, samples.data(), last_samples);
    else
      CDROM::DecodeXAADPCMChunks<false, false>(data, samples.data(), last_samples);
  }

  return codinginfo.GetSamplesPerSector() >> BoolToUInt8(codinginfo.IsStereo());
}

bool DiscTool::XACommand(const Args& args, Error* error)
{
  static constexpr u32 ANY = 0xFFFFFFFFu;
  static constexpr u8 JUNK_CHANNEL = 255;

  Disc disc;
  if (!OpenImage(args, args.positional[0], &disc, error))
    return false;

  std::string prefix;
  u32 start = 0, count;
  if (args.positional.size() > 1)
  {
    if (args.Has("-start") || args.Has("-count"))
    {
      Error::SetStringView(error, "-start/-count cannot be used with a file.");
      return false;
    }

    if (!disc.iso.Open(disc.image.get(), 1, error))
      return false;

    const std::optional<DiscFile> file = disc.FindFile(args.positional[1], error);
    if (!file.has_value())
      return false;

    if (file->entry.IsDirectory() || !disc.IsFileInImage(file.value()))
    {
      Error::SetStringFmt(error, "'{}' is a directory, or past the end of the image.", file->path);
      return false;
    }

    prefix = Path::SanitizeFileName(ToPrintable(Path::GetFileName(file->path)));
    start = file->GetLSN();
    count = file->GetSectorCount();
  }
  else
  {
    if (args.Has("-start"))
    {
      const std::optional<u32> lsn = disc.ParseLSN(args.Get("-start"), error);
      if (!lsn.has_value())
        return false;

      start = lsn.value();
    }

    if (start >= disc.GetSectorCount())
    {
      Error::SetStringFmt(error, "Sector is past the end of the disc ({} sectors)", disc.GetSectorCount());
      return false;
    }

    const u32 max_count = disc.GetSectorCount() - start;
    count = max_count;
    if (!args.GetNumber("-count", &count, error))
      return false;

    count = std::min(count, max_count);
    prefix = "disc";
  }

  u32 file_filter = ANY, channel_filter = ANY;
  if (!args.GetNumber("-file", &file_filter, error) || !args.GetNumber("-channel", &channel_filter, error))
    return false;

  ProgressCallback* const progress = GetProgress();
  progress->SetState("Decoding...", 0, count);

  // Keyed by file/channel. Streams are interleaved, and there can be many of them one after another.
  std::map<std::pair<u8, u8>, XAStream> streams;
  u32 num_files = 0, num_read_errors = 0, num_junk = 0;
  for (u32 i = 0; i < count; i++)
  {
    if ((i % 256) == 0)
      progress->SetProgressValue(i);

    std::array<u8, CDImage::RAW_SECTOR_SIZE> sector;
    const u32 lsn = start + i;
    if (disc.GetTrackMode(lsn) == CDImage::TrackMode::Audio)
      continue;

    if (!disc.ReadSector(lsn, sector))
    {
      num_read_errors++;
      continue;
    }

    if (!IsForm2Sector(sector))
      continue;

    CDROM::XASubHeader subheader;
    std::memcpy(&subheader, &sector[CDImage::SECTOR_SYNC_SIZE + CDImage::SECTOR_HEADER_SIZE], sizeof(subheader));
    if (!subheader.submode.audio || !subheader.submode.realtime ||
        (file_filter != ANY && subheader.file_number != file_filter) ||
        (channel_filter != ANY && subheader.channel_number != channel_filter))
    {
      continue;
    }

    // Same as the emulator, only play junk sectors if they have been asked for.
    if (subheader.channel_number == JUNK_CHANNEL && channel_filter != JUNK_CHANNEL)
    {
      num_junk++;
      continue;
    }

    XAStream& stream = streams[std::make_pair(subheader.file_number, subheader.channel_number)];
    if (stream.writer.IsOpen() && stream.codinginfo.bits != subheader.codinginfo.bits)
    {
      if (!stream.writer.Close(error))
        return false;
    }

    if (!stream.writer.IsOpen())
    {
      const std::string path =
        Path::Combine(args.Get("-out", "."), fmt::format("{}_f{}_c{:02}_{:03}.wav", prefix, subheader.file_number,
                                                         subheader.channel_number, stream.index++));
      const u32 sample_rate = subheader.codinginfo.IsHalfSampleRate() ? 18900 : 37800;
      const u32 num_channels = subheader.codinginfo.IsStereo() ? 2 : 1;
      if (!PrepareOutputFile(args, path, error) || !stream.writer.Open(path.c_str(), sample_rate, num_channels, error))
      {
        Error::AddPrefixFmt(error, "{}: ", path);
        return false;
      }

      stream.codinginfo = subheader.codinginfo;
      stream.last_samples = {};
      num_files++;
      Print("{}: LSN {}, {}Hz {} {}-bit\n", path, lsn, sample_rate, (num_channels == 2) ? "stereo" : "mono",
            subheader.codinginfo.Is8BitADPCM() ? 8 : 4);
    }

    std::array<s16, CDROM::XA_ADPCM_SAMPLES_PER_SECTOR_4BIT> samples;
    const u32 num_frames = DecodeXASector(sector, subheader.codinginfo, stream.last_samples.data(), samples);
    if (!stream.writer.WriteFrames(samples.data(), num_frames, error) ||
        (subheader.submode.eof && !stream.writer.Close(error)))
    {
      return false;
    }
  }

  for (auto& [key, stream] : streams)
  {
    if (stream.writer.IsOpen() && !stream.writer.Close(error))
      return false;
  }

  if (num_junk > 0)
    Warn("Skipped {} sectors with channel 255, use -channel 255 to decode them.", num_junk);

  if (num_read_errors > 0)
  {
    Error::SetStringFmt(error, "{} sectors could not be read.", num_read_errors);
    return false;
  }

  if (num_files == 0)
  {
    Error::SetStringView(error, "No XA audio found.");
    return false;
  }

  return true;
}

bool DiscTool::WriteCDDA(const Args& args, Disc& disc, u32 lsn, u32 count, const std::string& path, Error* error)
{
  static constexpr u32 FRAMES_PER_SECTOR = CDImage::RAW_SECTOR_SIZE / (sizeof(s16) * CDImage::AUDIO_CHANNELS);

  WAVWriter writer;
  if (!PrepareOutputFile(args, path, error) ||
      !writer.Open(path.c_str(), CDImage::AUDIO_SAMPLE_RATE, CDImage::AUDIO_CHANNELS, error))
  {
    return false;
  }

  ProgressCallback* const progress = GetProgress();
  progress->SetState(path, 0, count);

  for (u32 i = 0; i < count; i++)
  {
    if ((i % 256) == 0)
      progress->SetProgressValue(i);

    alignas(s16) std::array<u8, CDImage::RAW_SECTOR_SIZE> sector;
    if (!disc.ReadSector(lsn + i, sector))
    {
      Error::SetStringFmt(error, "Failed to read sector {}", lsn + i);
      return false;
    }

    if (!writer.WriteFrames(reinterpret_cast<const s16*>(sector.data()), FRAMES_PER_SECTOR, error))
      return false;
  }

  Print("{}: LSN {}, {} sectors\n", path, lsn, count);
  return writer.Close(error);
}

bool DiscTool::CDDACommand(const Args& args, Error* error)
{
  Disc disc;
  if (!OpenImage(args, args.positional[0], &disc, error))
    return false;

  if (args.positional.size() > 1)
  {
    if (!disc.iso.Open(disc.image.get(), 1, error))
      return false;

    const std::optional<DiscFile> file = disc.FindFile(args.positional[1], error);
    if (!file.has_value())
      return false;

    if (!disc.IsFileInImage(file.value()) || disc.GetTrackMode(file->GetLSN()) != CDImage::TrackMode::Audio)
    {
      Error::SetStringFmt(error, "'{}' is not in an audio track.", file->path);
      return false;
    }

    const std::string name = fmt::format("{}.wav", Path::SanitizeFileName(ToPrintable(Path::GetFileName(file->path))));
    return WriteCDDA(args, disc, file->GetLSN(), file->GetSectorCount(), Path::Combine(args.Get("-out", "."), name),
                     error);
  }

  u32 track_filter = 0;
  if (!args.GetNumber("-track", &track_filter, error))
    return false;

  u32 num_written = 0;
  for (const CDImage::Track& track : disc.image->GetTracks())
  {
    if (track.mode != CDImage::TrackMode::Audio || (track_filter != 0 && track.track_number != track_filter))
      continue;

    const std::string path = Path::Combine(args.Get("-out", "."), fmt::format("track{:02}.wav", track.track_number));
    if (!WriteCDDA(args, disc, track.start_lba - disc.GetLBA(0), disc.GetTrackLength(track.track_number), path, error))
      return false;

    num_written++;
  }

  if (num_written == 0)
  {
    Error::SetStringView(error, "No matching audio tracks.");
    return false;
  }

  return true;
}
