/**
 * @file tests/unit/test_network_quality_history.cpp
 * @brief Unit tests for NetworkQualityHistory persistence and summarization.
 */
#include "network_quality_history.h"

#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>

int main() {
  namespace fs = std::filesystem;
  const fs::path temp_file = fs::temp_directory_path() / "sunshine_netq_test.ndjson";
  fs::remove(temp_file);

  {
    netq::NetworkQualityHistory history(temp_file.string());
    const auto empty_summary = history.summarize();
    assert(empty_summary.session_count == 0);
    assert(!empty_summary.should_lower_profile);

    netq::SessionQualityRecord rec1;
    rec1.session_id = "s1";
    rec1.client_name = "TV \"Left\"\\Desk";
    rec1.timestamp_utc = "2026-12-26T00:00:00Z";
    rec1.duration_sec = 600;
    rec1.packet_loss_pct = 0.25;
    rec1.latency_ms = 18.0;
    rec1.jitter_ms = 2.5;
    rec1.bitrate_mbps = 45.0;
    rec1.resolution = "1920x1080";
    rec1.fps = 60;
    history.record_session(rec1);

    netq::SessionQualityRecord rec2 = rec1;
    rec2.session_id = "s2";
    rec2.packet_loss_pct = 3.5;
    history.record_session(rec2);

    assert(history.save());
  }

  {
    netq::NetworkQualityHistory reloaded(temp_file.string());
    assert(reloaded.load());
    const auto recent = reloaded.recent_sessions(1);
    assert(recent.size() == 1);
    assert(recent[0].session_id == "s2");
    assert(recent[0].client_name == "TV \"Left\"\\Desk");

    const auto summary = reloaded.summarize(2);
    assert(summary.session_count == 2);
    assert(summary.should_lower_profile);

    // Verify failed load preserves existing in-memory state.
    {
      std::ofstream corrupt(temp_file, std::ios::trunc);
      corrupt << "{broken-json\n";
    }
    assert(!reloaded.load());
    assert(reloaded.recent_sessions(5).size() == 2);
  }

  fs::remove(temp_file);
  return 0;
}
