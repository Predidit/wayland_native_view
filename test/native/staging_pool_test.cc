#ifdef NDEBUG
#error "staging_pool_test requires assertions"
#endif
#include <array>
#include <atomic>
#include <cassert>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

#include "wnv_render_bridge.h"

namespace {
constexpr size_t kRectCount = 3;

int RectHeight(uint64_t version, size_t index) {
  return 4 + static_cast<int>((version + index) % 5);
}

size_t PixelBytes(uint64_t version) {
  size_t bytes = 0;
  for (size_t i = 0; i < kRectCount; ++i)
    bytes += 16 * RectHeight(version, i) * 4;
  return bytes;
}

uint8_t PixelByte(uint64_t version, size_t index) {
  return static_cast<uint8_t>(version * 29 + index * 17 + (index >> 3));
}

void Fill(wnv::ShmUpload& upload, uint64_t version) {
  upload.version = version;
  upload.full = version % 3 == 0;
  upload.rects.resize(kRectCount);
  size_t offset = 0;
  for (size_t i = 0; i < kRectCount; ++i) {
    const int height = RectHeight(version, i);
    upload.rects[i] = {static_cast<int>(version % 31 + i * 17),
                       static_cast<int>(version % 23 + i * 9),
                       16, height, offset};
    offset += 16 * height * 4;
  }
  upload.pixels.resize(offset);
  for (size_t i = 0; i < upload.pixels.size(); ++i)
    upload.pixels[i] = PixelByte(version, i);
}

void Check(const wnv::ShmUpload& upload, uint64_t version) {
  assert(upload.version == version);
  assert(upload.full == (version % 3 == 0));
  assert(upload.rects.size() == kRectCount);
  assert(upload.pixels.size() == PixelBytes(version));
  size_t offset = 0;
  for (size_t i = 0; i < kRectCount; ++i) {
    const auto& rect = upload.rects[i];
    assert(rect.x == static_cast<int>(version % 31 + i * 17));
    assert(rect.y == static_cast<int>(version % 23 + i * 9));
    assert(rect.width == 16);
    assert(rect.height == RectHeight(version, i));
    assert(rect.offset == offset);
    offset += 16 * rect.height * 4;
  }
  assert(offset == upload.pixels.size());
  for (size_t i = 0; i < upload.pixels.size(); ++i)
    assert(upload.pixels[i] == PixelByte(version, i));
}

void RetainedSnapshot() {
  auto pool = std::make_shared<wnv::ShmUploadPool>();
  auto upload = pool->Acquire(PixelBytes(1));
  Fill(*upload, 1);
  const auto* allocation = upload.get();
  const auto* pixels = upload->pixels.data();
  const size_t capacity = upload->pixels.capacity();
  std::shared_ptr<const wnv::ShmUpload> snapshot = upload;
  std::weak_ptr<const wnv::ShmUpload> old_owner = snapshot;
  upload.reset();

  auto newer = pool->Acquire(PixelBytes(2));
  assert(newer.get() != allocation);
  Fill(*newer, 2);
  Check(*snapshot, 1);

  std::thread worker([snapshot = std::move(snapshot)]() mutable {
    Check(*snapshot, 1);
    snapshot.reset();
  });
  worker.join();
  assert(old_owner.expired());

  auto reused = pool->Acquire(PixelBytes(1));
  assert(reused.get() == allocation);
  assert(reused->pixels.data() == pixels);
  assert(reused->pixels.capacity() == capacity);
  assert(old_owner.owner_before(reused) || reused.owner_before(old_owner));
  Check(*reused, 1);
  Fill(*reused, 3);
  Check(*newer, 2);
}

void ConcurrentBatches() {
  constexpr size_t kReaders = 4;
  constexpr size_t kIterations = 10000;
  constexpr size_t kBatchSize = 3;
  constexpr size_t kWindow = 8;
  struct Batch {
    uint64_t first_version = 0;
    std::array<std::shared_ptr<const wnv::ShmUpload>, kBatchSize> uploads;
  };
  struct Queue {
    std::mutex mu;
    std::condition_variable ready;
    std::deque<Batch> batches;
    std::atomic<size_t> completed{0};
  };
  auto pool = std::make_shared<wnv::ShmUploadPool>();
  std::array<Queue, kReaders> queues;
  std::array<std::thread, kReaders> readers;
  for (size_t i = 0; i < kReaders; ++i) {
    readers[i] = std::thread([&, i] {
      auto& queue = queues[i];
      for (size_t round = 0; round < kIterations; ++round) {
        Batch batch;
        {
          std::unique_lock<std::mutex> lock(queue.mu);
          queue.ready.wait(lock, [&] { return !queue.batches.empty(); });
          batch = std::move(queue.batches.front());
          queue.batches.pop_front();
        }
        assert(batch.first_version == round * kBatchSize + 1);
        // Both reading and final release stay outside the queue lock.
        for (size_t j = 0; j < kBatchSize; ++j) {
          assert(batch.uploads[j]);
          Check(*batch.uploads[j], batch.first_version + j);
        }
        batch = Batch{};
        queue.completed.store(round + 1, std::memory_order_relaxed);
      }
    });
  }

  size_t reused = 0;
  for (size_t round = 0; round < kIterations; ++round) {
    // Relaxed completion provides backpressure, not a reclamation barrier.
    for (auto& queue : queues) {
      while (round >= queue.completed.load(std::memory_order_relaxed) + kWindow)
        std::this_thread::yield();
    }
    Batch batch;
    batch.first_version = round * kBatchSize + 1;
    for (size_t j = 0; j < kBatchSize; ++j) {
      const uint64_t version = batch.first_version + j;
      auto upload = pool->Acquire(PixelBytes(version));
      if (upload->version != 0) ++reused;
      Fill(*upload, version);
      batch.uploads[j] = std::move(upload);
    }
    for (auto& queue : queues) {
      {
        std::lock_guard<std::mutex> lock(queue.mu);
        queue.batches.push_back(batch);
      }
      queue.ready.notify_one();
    }
  }

  for (auto& queue : queues) {
    while (queue.completed.load(std::memory_order_relaxed) != kIterations)
      std::this_thread::yield();
  }
  // Reclaim before join can provide an unrelated happens-before edge.
  std::array<std::shared_ptr<wnv::ShmUpload>, 8> reclaimed;
  for (size_t i = 0; i < reclaimed.size(); ++i) {
    const uint64_t version = kIterations * kBatchSize + i + 1;
    reclaimed[i] = pool->Acquire(PixelBytes(version));
    Fill(*reclaimed[i], version);
    Check(*reclaimed[i], version);
  }
  for (auto& reader : readers) reader.join();
  assert(reused > 0);
  for (const auto& queue : queues) assert(queue.batches.empty());
}

void OutlivesProducer() {
  std::weak_ptr<wnv::ShmUploadPool> weak_pool;
  std::shared_ptr<const wnv::ShmUpload> snapshot;
  {
    auto pool = std::make_shared<wnv::ShmUploadPool>();
    weak_pool = pool;
    auto upload = pool->Acquire(PixelBytes(7));
    Fill(*upload, 7);
    snapshot = std::move(upload);
  }
  assert(!weak_pool.expired());
  Check(*snapshot, 7);
  {
    auto pool = weak_pool.lock();
    assert(pool);
    auto upload = pool->Acquire(PixelBytes(8));
    assert(upload.get() != snapshot.get());
    Fill(*upload, 8);
  }
  std::thread worker([snapshot = std::move(snapshot)]() mutable {
    Check(*snapshot, 7);
    snapshot.reset();
  });
  worker.join();
  assert(weak_pool.expired());
}

void IdleCountLimit() {
  constexpr size_t kUploads = 12;
  auto pool = std::make_shared<wnv::ShmUploadPool>();
  std::array<std::shared_ptr<wnv::ShmUpload>, kUploads> uploads;
  for (size_t i = 0; i < uploads.size(); ++i) {
    uploads[i] = pool->Acquire(PixelBytes(i + 1));
    Fill(*uploads[i], i + 1);
  }
  for (auto& upload : uploads) upload.reset();

  // Markers distinguish retained objects from fresh allocations at reused addresses.
  std::array<bool, kUploads> seen{};
  size_t cached = 0;
  for (auto& upload : uploads) {
    upload = pool->Acquire(PixelBytes(1));
    const uint64_t version = upload->version;
    if (version != 0) {
      assert(version <= kUploads);
      assert(!seen[version - 1]);
      seen[version - 1] = true;
      Check(*upload, version);
      ++cached;
    } else {
      assert(!upload->full);
      assert(upload->rects.empty());
      assert(upload->pixels.empty());
    }
  }
  assert(cached == 8);
}
}  // namespace

int main() {
  RetainedSnapshot();
  ConcurrentBatches();
  OutlivesProducer();
  IdleCountLimit();
  std::puts("staging_pool_test: PASS");
  return 0;
}
