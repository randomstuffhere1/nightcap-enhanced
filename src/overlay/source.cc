#include "overlay/source.h"

#include <atomic>
#include <ctime>
#include <mutex>
#include <utility>

#include "overlay/shared_slot.h"
#include "runtime/server_info.h"

namespace nightcap::graphics {
namespace {

overlay::SharedSlot<OverlaySource>& Slot() {
  static auto* slot = new overlay::SharedSlot<OverlaySource>();
  return *slot;
}

std::atomic<bool> g_has_source{false};
std::atomic<float> g_scale{1.0F};

constexpr std::int64_t kSecondUs = 1000000;
constexpr std::size_t kPacingSamples = 6;
// Two queries this close together are one present: the compositor asks whether
// the layer has content before it asks for the frame.
constexpr std::int64_t kSamePresentGapUs = 1000;

std::int64_t MonotonicMicros() {
  timespec now{};
  clock_gettime(CLOCK_MONOTONIC, &now);
  return static_cast<std::int64_t>(now.tv_sec) * kSecondUs + now.tv_nsec / 1000;
}

std::mutex g_pacing_mutex;
std::array<std::int64_t, kPacingSamples> g_presents_us{};
std::size_t g_present_next = 0;
std::size_t g_present_count = 0;
std::int64_t g_last_present_us = 0;

}  // namespace

void RecordOverlayPresent() {
  const std::int64_t now_us = MonotonicMicros();
  std::lock_guard<std::mutex> lock(g_pacing_mutex);
  if (g_last_present_us != 0 && now_us - g_last_present_us < kSamePresentGapUs) {
    return;
  }
  g_last_present_us = now_us;
  g_presents_us[g_present_next] = now_us;
  g_present_next = (g_present_next + 1) % kPacingSamples;
  if (g_present_count < kPacingSamples) {
    ++g_present_count;
  }
}

bool OverlayPresentsAreSteady() {
  std::lock_guard<std::mutex> lock(g_pacing_mutex);
  if (g_present_count < kPacingSamples) {
    return false;
  }
  // present_next points at the oldest kept present once the ring is full, so
  // walking from it yields the intervals in the order they happened.
  std::array<std::int64_t, kPacingSamples> intervals{};
  std::int64_t previous = 0;
  for (std::size_t index = 0; index < kPacingSamples; ++index) {
    const std::int64_t present =
        g_presents_us[(g_present_next + index) % kPacingSamples];
    if (index > 0) {
      intervals[index - 1] = present - previous;
    }
    previous = present;
  }
  return mocktail::runtime::PresentIntervalsAreSteady(intervals.data(),
                                                      kPacingSamples - 1);
}

void SetOverlaySource(std::shared_ptr<OverlaySource> source) {
  const bool has = source != nullptr;
  Slot().store(std::move(source));
  g_has_source.store(has, std::memory_order_release);
}

std::shared_ptr<OverlaySource> CurrentOverlaySource() {
  if (!g_has_source.load(std::memory_order_acquire)) return nullptr;
  return Slot().load();
}

bool HasOverlaySource() { return g_has_source.load(std::memory_order_relaxed); }

void SetOverlayScale(float scale) {
  g_scale.store(scale, std::memory_order_relaxed);
}

std::shared_ptr<const OverlayFrame> PresentOverlay(std::uint32_t pixel_width,
                                                   std::uint32_t pixel_height) {
  RecordOverlayPresent();
  const std::shared_ptr<OverlaySource> source = CurrentOverlaySource();
  if (source == nullptr) return nullptr;
  source->NoteView(pixel_width, pixel_height,
                   g_scale.load(std::memory_order_relaxed));
  return source->Frame();
}

}  // namespace nightcap::graphics

extern "C" bool nightcap_overlay_present(
    std::uint32_t pixel_width, std::uint32_t pixel_height,
    std::shared_ptr<const nightcap::graphics::OverlayFrame>* frame) {
  *frame = nightcap::graphics::PresentOverlay(pixel_width, pixel_height);
  return *frame != nullptr && (*frame)->count > 0;
}
