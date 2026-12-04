#include "runtime/server_monitor.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

namespace mocktail::runtime {
namespace {

constexpr std::int64_t kSecond = 1000000;

struct Fakes {
  std::atomic<int> lookups{0};
  std::atomic<std::uint64_t> frames{0};

  ServerMonitor::Options Options() {
    ServerMonitor::Options options;
    options.hook = false;
    options.look_up = [this](const std::string& address, const std::atomic<bool>*) {
      ++lookups;
      return address == "128.116.1.2" ? std::string("Frankfurt, Hesse, DE")
                                       : std::string();
    };
    options.look_up_region = [](const std::string&, const std::atomic<bool>*) {
      return std::string();
    };
    options.frames = [this] { return frames.load(); };
    return options;
  }
};

// The lookup runs on another thread: tick until it lands.
std::string LocationAfterTicks(ServerMonitor* monitor, std::int64_t* now) {
  for (int i = 0; i < 200; ++i) {
    *now += 1000;
    monitor->NotePacket(false, 100, *now);
    monitor->Tick(*now);
    const std::string location = monitor->Snapshot().location;
    if (!location.empty()) return location;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return {};
}

TEST(ServerMonitorTest, LooksUpTheLocationOnlyWhileSomeoneWantsIt) {
  Fakes fakes;
  ServerMonitor monitor(fakes.Options());
  std::int64_t now = 10 * kSecond;
  monitor.NoteJoin("128.116.1.2", 50000);
  monitor.NotePacket(false, 100, now);
  monitor.Tick(now);
  const ServerSnapshot first = monitor.Snapshot();
  EXPECT_TRUE(first.in_game);
  EXPECT_EQ(first.address, "128.116.1.2");
  EXPECT_EQ(first.port, 50000);
  EXPECT_EQ(first.join, 1u);
  for (int i = 0; i < 5; ++i) monitor.Tick(now += 1000);
  EXPECT_EQ(fakes.lookups.load(), 0) << "nobody asked for the location";

  monitor.WantLocation(ServerMonitor::Wanter::kPlugins, true);
  EXPECT_EQ(LocationAfterTicks(&monitor, &now), "Frankfurt, Hesse, DE");
  EXPECT_EQ(fakes.lookups.load(), 1);

  // The same server again: from the cache, with a new join number.
  monitor.NoteJoin("128.116.1.2", 50000);
  EXPECT_EQ(LocationAfterTicks(&monitor, &now), "Frankfurt, Hesse, DE");
  EXPECT_EQ(monitor.Snapshot().join, 2u);
  EXPECT_EQ(fakes.lookups.load(), 1);

  // Another server, once nobody wants it: the old location is gone.
  monitor.WantLocation(ServerMonitor::Wanter::kPlugins, false);
  monitor.NoteJoin("10.0.0.9", 50001);
  for (int i = 0; i < 5; ++i) monitor.Tick(now += 1000);
  EXPECT_EQ(monitor.Snapshot().location, "");
  EXPECT_EQ(fakes.lookups.load(), 1);
}

TEST(ServerMonitorTest, TellsTheListenerEachSecondAndOnceWhenTheGameIsLeft) {
  Fakes fakes;
  ServerMonitor monitor(fakes.Options());
  std::vector<ServerSnapshot> heard;
  monitor.SetListener([&](const ServerSnapshot& snapshot) { heard.push_back(snapshot); });
  std::int64_t now = 10 * kSecond;
  monitor.Tick(now);
  monitor.NoteJoin("128.116.1.2", 50000);
  // Three seconds in a game at 60 frames a second, ticking every 250 ms.
  for (int tick = 1; tick <= 12; ++tick) {
    now += kSecond / 4;
    fakes.frames += 15;
    monitor.NotePacket(false, 100, now);
    monitor.Tick(now);
  }
  ASSERT_EQ(heard.size(), 3u);
  EXPECT_TRUE(heard.back().in_game);
  EXPECT_EQ(heard.back().fps, 60);
  // Silence: the game is left after 5 seconds without packets.
  for (int tick = 0; tick < 40; ++tick) monitor.Tick(now += kSecond / 4);
  ASSERT_GE(heard.size(), 4u);
  EXPECT_FALSE(heard.back().in_game);
  const std::size_t after_leaving = heard.size();
  for (int tick = 0; tick < 12; ++tick) monitor.Tick(now += kSecond / 4);
  EXPECT_EQ(heard.size(), after_leaving) << "nothing more until the next game";
}

TEST(ServerMonitorTest, AsksRobloxForTheRegionBeforeTheAddressLookup) {
  Fakes fakes;
  ServerMonitor::Options options = fakes.Options();
  std::atomic<int> region_lookups{0};
  options.look_up_region = [&](const std::string& server_id,
                               const std::atomic<bool>*) {
    ++region_lookups;
    return server_id == "8281393821" ? std::string("IAD") : std::string();
  };
  ServerMonitor monitor(options);
  std::int64_t now = 10 * kSecond;
  monitor.NoteJoin("128.116.1.2", 50000);
  monitor.ObserveJoinedServer("8281393821");
  monitor.NotePacket(false, 100, now);
  monitor.Tick(now);
  monitor.WantLocation(ServerMonitor::Wanter::kOverlay, true);
  std::string location;
  for (int i = 0; i < 200 && location.empty(); ++i) {
    now += 1000;
    monitor.Tick(now);
    location = monitor.Snapshot().location;
    if (location.empty()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
  }
  EXPECT_EQ(location, "IAD");
  EXPECT_EQ(monitor.Snapshot().source, "Roblox");
  EXPECT_EQ(region_lookups.load(), 1);
  EXPECT_EQ(fakes.lookups.load(), 0)
      << "the address lookup must not be sent to a third party";
}

}  // namespace
}  // namespace mocktail::runtime
