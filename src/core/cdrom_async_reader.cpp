// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "cdrom_async_reader.h"
#include "host.h"

#include "common/assert.h"
#include "common/error.h"
#include "common/log.h"
#include "common/threading.h"
#include "common/timer.h"

LOG_CHANNEL(CDROMAsyncReader);

namespace CDROMAsyncReader {

static bool IsReadaheadEnabled();
static void EmptyBuffers();
static bool ReadSectorIntoBuffer(std::unique_lock<Threading::Mutex>& lock);
static void ReadSectorNonThreaded(CDImage::LBA lba);
static bool InternalReadSectorUncached(CDImage::LBA lba, CDImage::SubChannelQ* subq, SectorBuffer* data);

static void WorkerThreadEntryPoint();

struct Locals
{
  std::unique_ptr<CDImage> media;

  // Only the atomics are read without the mutex held, the rest are protected by it.
  CDImage::LBA next_position = 0;

  bool shutdown_flag = false;
  bool readahead_enabled = false;

  bool is_reading = false;
  bool can_readahead = false;
  bool seek_error = false;

  std::vector<BufferSlot> buffers;
  u32 buffer_back = 0;

  ALIGN_TO_CACHE_LINE std::atomic<u32> buffer_front{0};
  std::atomic<u32> buffer_count{0};
  std::atomic_bool next_position_set{false};

  Threading::Mutex mutex;
  Threading::ConditionVariable do_read_cv;
  Threading::ConditionVariable notify_read_complete_cv;

  Threading::Thread read_thread;
};

static Locals s_locals;

} // namespace CDROMAsyncReader

CDImage::LBA CDROMAsyncReader::GetLastReadSector()
{
  return s_locals.buffers[s_locals.buffer_front.load(std::memory_order_relaxed)].lba;
}

const CDROMAsyncReader::SectorBuffer& CDROMAsyncReader::GetSectorBuffer()
{
  return s_locals.buffers[s_locals.buffer_front.load(std::memory_order_relaxed)].data;
}

const CDImage::SubChannelQ& CDROMAsyncReader::GetSectorSubQ()
{
  return s_locals.buffers[s_locals.buffer_front.load(std::memory_order_relaxed)].subq;
}

u32 CDROMAsyncReader::GetBufferedSectorCount()
{
  return s_locals.buffer_count.load(std::memory_order_acquire);
}

bool CDROMAsyncReader::HasBufferedSectors()
{
  return (s_locals.buffer_count.load(std::memory_order_acquire) > 0);
}

u32 CDROMAsyncReader::GetReadaheadCount()
{
  return s_locals.readahead_enabled ? static_cast<u32>(s_locals.buffers.size()) : 0;
}

bool CDROMAsyncReader::HasMedia()
{
  return static_cast<bool>(s_locals.media);
}

CDImage* CDROMAsyncReader::GetMedia()
{
  return s_locals.media.get();
}

const std::string& CDROMAsyncReader::GetMediaPath()
{
  return s_locals.media->GetPath();
}

bool CDROMAsyncReader::ProcessStartup(Error* error)
{
  if (!s_locals.read_thread.Start(&CDROMAsyncReader::WorkerThreadEntryPoint))
  {
    Error::SetStringView(error, "Failed to start CDROMAsyncReader thread");
    return false;
  }

  return true;
}

void CDROMAsyncReader::ProcessShutdown()
{
  {
    std::lock_guard lock(s_locals.mutex);
    s_locals.shutdown_flag = true;
    s_locals.do_read_cv.notify_one();
  }

  s_locals.read_thread.Join();

  // Clear the flag so the worker doesn't exit straight away if it's started again.
  s_locals.shutdown_flag = false;
}

void CDROMAsyncReader::SetReadaheadSectors(u32 readahead_sectors)
{
  CancelReadahead();
  EmptyBuffers();
  s_locals.buffers.clear();
  s_locals.buffers.resize(std::max(readahead_sectors, 1u));
  s_locals.readahead_enabled = (readahead_sectors >= 1);
  DEV_LOG("Readahead set to {} sectors", readahead_sectors);
}

void CDROMAsyncReader::SetMedia(std::unique_ptr<CDImage> media)
{
  CancelReadahead();
  s_locals.media = std::move(media);
}

std::unique_ptr<CDImage> CDROMAsyncReader::RemoveMedia()
{
  CancelReadahead();
  return std::move(s_locals.media);
}

bool CDROMAsyncReader::Precache(ProgressCallback* callback, Error* error)
{
  WaitForIdle();

  std::unique_lock lock(s_locals.mutex);
  if (!s_locals.media)
    return false;
  else if (s_locals.media->IsPrecached())
    return true;

  const CDImage::PrecacheResult res = s_locals.media->Precache(callback, error);
  if (res == CDImage::PrecacheResult::Unsupported)
  {
    // fall back to copy precaching
    std::unique_ptr<CDImage> memory_image = CDImage::CreateMemoryImage(s_locals.media.get(), callback, error);
    if (memory_image)
    {
      const CDImage::LBA lba = s_locals.media->GetPositionOnDisc();
      if (!memory_image->Seek(lba)) [[unlikely]]
      {
        ERROR_LOG("Failed to seek to LBA {} in memory image", lba);
        return false;
      }

      s_locals.media.reset();
      s_locals.media = std::move(memory_image);
      return true;
    }
    else
    {
      return false;
    }
  }

  return (res == CDImage::PrecacheResult::Success);
}

void CDROMAsyncReader::QueueReadSector(CDImage::LBA lba)
{
  if (!IsReadaheadEnabled())
  {
    ReadSectorNonThreaded(lba);
    return;
  }

  std::unique_lock lock(s_locals.mutex);

  // If there's already a seek pending, the existing buffers belong to the
  // old position and must not satisfy this newer request.
  if (!s_locals.next_position_set.load(std::memory_order_relaxed))
  {
    const u32 buffer_count = s_locals.buffer_count.load(std::memory_order_relaxed);
    if (buffer_count > 0)
    {
      // don't re-read the same sector if it was the last one we read
      // the CDC code does this when seeking->reading
      const u32 buffer_front = s_locals.buffer_front.load(std::memory_order_relaxed);
      if (s_locals.buffers[buffer_front].lba == lba)
      {
        DEBUG_LOG("Skipping re-reading same sector {}", lba);
        return;
      }

      // The worker sets the in-flight slot's LBA before unlocking, but only counts it once the read completes.
      const u32 offset = lba - s_locals.buffers[buffer_front].lba;
      const u32 slots = buffer_count + (s_locals.is_reading ? 1u : 0u);
      const u32 next_buffer = (buffer_front + offset) % static_cast<u32>(s_locals.buffers.size());
      if (offset < slots && s_locals.buffers[next_buffer].lba == lba)
      {
        // great, don't need a seek, but still kick the thread to start reading ahead again
        DEBUG_LOG("Readahead buffer hit for sector {}", lba);
        s_locals.buffer_front.store(next_buffer, std::memory_order_relaxed);
        s_locals.buffer_count.store(buffer_count - offset, std::memory_order_relaxed);
        s_locals.can_readahead = true;

        // A worker that's mid-read isn't waiting, and will see the free slots when it finishes.
        if (!s_locals.is_reading)
          s_locals.do_read_cv.notify_one();

        return;
      }
    }
  }

  // We either missed, or another seek was already queued.
  // Replace the pending position so the newest request wins.
  DEBUG_LOG("Readahead buffer miss, queueing seek to {}", lba);
  s_locals.next_position = lba;
  s_locals.next_position_set.store(true, std::memory_order_relaxed);

  // Read ahead after the seek, unless readahead is paused or cancelled before then.
  s_locals.can_readahead = true;
  s_locals.do_read_cv.notify_one();
}

bool CDROMAsyncReader::ReadSectorUncached(CDImage::LBA lba, CDImage::SubChannelQ* subq, SectorBuffer* data)
{
  if (!IsReadaheadEnabled())
    return InternalReadSectorUncached(lba, subq, data);

  std::unique_lock lock(s_locals.mutex);

  // Pause readahead, so we only wait for the sector or seek in progress, not for the whole buffer to fill.
  // A queued seek still runs first, so the checks below don't see the buffers it replaces.
  const bool was_reading_ahead = s_locals.can_readahead;
  s_locals.can_readahead = false;
  s_locals.notify_read_complete_cv.wait(
    lock, []() { return !s_locals.is_reading && !s_locals.next_position_set.load(std::memory_order_relaxed); });

  // read while the lock is held so it has to wait
  const CDImage::LBA prev_lba = s_locals.media->GetPositionOnDisc();
  const bool result = InternalReadSectorUncached(lba, subq, data);
  if (!s_locals.media->Seek(prev_lba)) [[unlikely]]
  {
    ERROR_LOG("Failed to re-seek to cached position {}", prev_lba);
    return result;
  }

  // Resume readahead, unless the worker stopped on a failed seek or read while we were waiting.
  if (!was_reading_ahead)
    return result;
  if (s_locals.seek_error)
    return result;

  // A failed read doesn't advance the position, so resuming would read the same sector again.
  const u32 last_slot =
    (s_locals.buffer_back + static_cast<u32>(s_locals.buffers.size()) - 1) % static_cast<u32>(s_locals.buffers.size());
  if (s_locals.buffer_count.load(std::memory_order_relaxed) > 0 && !s_locals.buffers[last_slot].result)
    return result;

  s_locals.can_readahead = true;
  s_locals.do_read_cv.notify_one();
  return result;
}

bool CDROMAsyncReader::InternalReadSectorUncached(CDImage::LBA lba, CDImage::SubChannelQ* subq, SectorBuffer* data)
{
  if (s_locals.media->GetPositionOnDisc() != lba && !s_locals.media->Seek(lba)) [[unlikely]]
  {
    WARNING_LOG("Seek to LBA {} failed", lba);
    return false;
  }

  if (!s_locals.media->ReadRawSector(data, subq)) [[unlikely]]
  {
    WARNING_LOG("Read of LBA {} failed", lba);
    return false;
  }

  return true;
}

bool CDROMAsyncReader::WaitForReadToComplete()
{
  if (!s_locals.next_position_set.load(std::memory_order_acquire) &&
      s_locals.buffer_count.load(std::memory_order_acquire) > 0)
  {
    const u32 buffer_index = s_locals.buffer_front.load(std::memory_order_relaxed);
    TRACE_LOG("Returning sector {}", s_locals.buffers[buffer_index].lba);
    return s_locals.buffers[buffer_index].result;
  }

  Timer wait_timer;
  DEBUG_LOG("Sector read pending, waiting");

  std::unique_lock lock(s_locals.mutex);
  s_locals.notify_read_complete_cv.wait(lock, []() {
    return (s_locals.buffer_count.load(std::memory_order_relaxed) > 0 || s_locals.seek_error) &&
           !s_locals.next_position_set.load(std::memory_order_relaxed);
  });
  if (s_locals.seek_error) [[unlikely]]
  {
    s_locals.seek_error = false;
    return false;
  }

  const u32 front = s_locals.buffer_front.load(std::memory_order_relaxed);
  const double wait_time = wait_timer.GetTimeMilliseconds();
  if (wait_time > 1.0f) [[unlikely]]
    WARNING_LOG("Had to wait {:.2f} msec for LBA {}", wait_time, s_locals.buffers[front].lba);

  TRACE_LOG("Returning sector {} after waiting", s_locals.buffers[front].lba);
  return s_locals.buffers[front].result;
}

void CDROMAsyncReader::WaitForIdle()
{
  if (!IsReadaheadEnabled())
    return;

  // The worker may have been told to read ahead but not woken up yet, so wait for it to finish.
  std::unique_lock lock(s_locals.mutex);
  s_locals.notify_read_complete_cv.wait(lock, []() {
    return (!s_locals.is_reading && !s_locals.can_readahead &&
            !s_locals.next_position_set.load(std::memory_order_relaxed));
  });
}

bool CDROMAsyncReader::IsReadaheadEnabled()
{
  // NOTE: Not called on worker thread.
  DebugAssert(Host::IsOnCoreThread());
  return s_locals.readahead_enabled;
}

void CDROMAsyncReader::EmptyBuffers()
{
  s_locals.buffer_front.store(0, std::memory_order_relaxed);
  s_locals.buffer_back = 0;
  s_locals.buffer_count.store(0, std::memory_order_relaxed);
}

bool CDROMAsyncReader::ReadSectorIntoBuffer(std::unique_lock<Threading::Mutex>& lock)
{
  Timer timer;

  const u32 slot = s_locals.buffer_back;
  s_locals.buffer_back = (slot + 1) % static_cast<u32>(s_locals.buffers.size());

  BufferSlot& buffer = s_locals.buffers[slot];
  buffer.lba = s_locals.media->GetPositionOnDisc();
  s_locals.is_reading = true;
  lock.unlock();

  TRACE_LOG("Reading LBA {}...", buffer.lba);

  const bool read_result = s_locals.media->ReadRawSector(buffer.data.data(), &buffer.subq);
  buffer.result = read_result;
  if (buffer.result) [[likely]]
  {
    const double read_time = timer.GetTimeMilliseconds();
    if (read_time > 1.0f) [[unlikely]]
      DEV_LOG("Read LBA {} took {:.2f} msec", buffer.lba, read_time);
  }
  else
  {
    ERROR_LOG("Read of LBA {} failed", buffer.lba);
  }

  lock.lock();
  s_locals.is_reading = false;

  // Release, because the core thread reads the sector without the lock once it sees the new count.
  s_locals.buffer_count.store(s_locals.buffer_count.load(std::memory_order_relaxed) + 1, std::memory_order_release);

  // Only the core thread waits for reads.
  s_locals.notify_read_complete_cv.notify_one();
  return read_result;
}

void CDROMAsyncReader::ReadSectorNonThreaded(CDImage::LBA lba)
{
  Timer timer;

  Assert(!s_locals.buffers.empty());
  s_locals.seek_error = false;
  EmptyBuffers();

  if (s_locals.media->GetPositionOnDisc() != lba && !s_locals.media->Seek(lba))
  {
    WARNING_LOG("Seek to LBA {} failed", lba);
    s_locals.seek_error = true;
    return;
  }

  BufferSlot& buffer = s_locals.buffers.front();
  buffer.lba = s_locals.media->GetPositionOnDisc();

  TRACE_LOG("Reading LBA {}...", buffer.lba);

  buffer.result = s_locals.media->ReadRawSector(buffer.data.data(), &buffer.subq);
  if (buffer.result) [[likely]]
  {
    const double read_time = timer.GetTimeMilliseconds();
    if (read_time > 1.0f) [[unlikely]]
      DEV_LOG("Read LBA {} took {:.2f} msec", buffer.lba, read_time);
  }
  else
  {
    ERROR_LOG("Read of LBA {} failed", buffer.lba);
  }

  s_locals.buffer_count.store(1, std::memory_order_relaxed);
}

void CDROMAsyncReader::CancelReadahead()
{
  DEV_LOG("Cancelling readahead");

  std::unique_lock lock(s_locals.mutex);

  // Stop readahead first, so we only wait for the sector or seek in progress, not for the whole buffer to fill.
  // A seek that hasn't started yet is dropped, because its buffers would be thrown away anyway.
  s_locals.can_readahead = false;
  s_locals.next_position_set.store(false, std::memory_order_relaxed);
  s_locals.notify_read_complete_cv.wait(lock, []() { return !s_locals.is_reading; });

  EmptyBuffers();
}

void CDROMAsyncReader::WorkerThreadEntryPoint()
{
  Threading::SetNameOfCurrentThread("CDROM Async Reader");

  std::unique_lock lock(s_locals.mutex);

  for (;;)
  {
    s_locals.do_read_cv.wait(lock, []() {
      return (s_locals.shutdown_flag || s_locals.next_position_set.load(std::memory_order_relaxed) ||
              s_locals.can_readahead);
    });
    if (s_locals.shutdown_flag)
      break;

    for (;;)
    {
      if (s_locals.next_position_set.load(std::memory_order_relaxed))
      {
        // discard buffers, we're seeking to a new location
        const CDImage::LBA seek_location = s_locals.next_position;
        EmptyBuffers();

        // Release, so the core thread's lock-free check sees the emptied buffers once it sees this.
        s_locals.next_position_set.store(false, std::memory_order_release);
        s_locals.seek_error = false;
        s_locals.is_reading = true;
        lock.unlock();

        // seek without lock held in case it takes time
        DEBUG_LOG("Seeking to LBA {}...", seek_location);
        const bool seek_result =
          (s_locals.media->GetPositionOnDisc() == seek_location || s_locals.media->Seek(seek_location));

        lock.lock();
        s_locals.is_reading = false;

        // did another request come in? abort if so
        if (s_locals.next_position_set.load(std::memory_order_relaxed))
          continue;

        // did we fail the seek?
        if (!seek_result) [[unlikely]]
        {
          // add the error result, and don't try to read ahead
          WARNING_LOG("Seek to LBA {} failed", seek_location);
          s_locals.seek_error = true;
          s_locals.can_readahead = false;
          s_locals.notify_read_complete_cv.notify_one();
          break;
        }

        // was readahead cancelled or paused while we were seeking?
        if (!s_locals.can_readahead)
        {
          s_locals.notify_read_complete_cv.notify_one();
          break;
        }
      }

      if (!s_locals.can_readahead)
        break;

      // readahead time! read as many sectors as we have space for
      DEBUG_LOG("Reading ahead {} sectors...",
                static_cast<u32>(s_locals.buffers.size()) - s_locals.buffer_count.load(std::memory_order_relaxed));
      while (s_locals.buffer_count.load(std::memory_order_relaxed) < static_cast<u32>(s_locals.buffers.size()))
      {
        if (s_locals.next_position_set.load(std::memory_order_relaxed))
        {
          // a seek request came in while we're reading, so bail out
          break;
        }

        // readahead was cancelled or paused after the last sector
        if (!s_locals.can_readahead)
          break;

        // stop reading if we hit the end or get an error
        if (!ReadSectorIntoBuffer(lock))
          break;
      }

      // go straight to a new seek, keeping the readahead that was queued with it
      if (s_locals.next_position_set.load(std::memory_order_relaxed))
        continue;

      // readahead buffer is full or errored at this point
      s_locals.can_readahead = false;
      s_locals.notify_read_complete_cv.notify_one();
      break;
    }
  }
}
