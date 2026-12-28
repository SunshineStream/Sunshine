/**
 * @file src/network_quality_history.h
 * @brief Declarations for storing and summarizing per-session network quality metrics.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace netq {

/**
 * @brief Network quality metrics captured for a single streaming session.
 */
struct SessionQualityRecord {
  std::string session_id;
  std::string client_name;
  std::string timestamp_utc;
  uint64_t duration_sec = 0;
  double packet_loss_pct = 0.0;
  double latency_ms = 0.0;
  double jitter_ms = 0.0;
  double bitrate_mbps = 0.0;
  std::string resolution;
  int fps = 0;
};

/**
 * @brief Aggregated network quality metrics and profile recommendation.
 */
struct QualitySummary {
  size_t session_count = 0;
  double avg_packet_loss_pct = 0.0;
  double avg_latency_ms = 0.0;
  double avg_jitter_ms = 0.0;
  double avg_bitrate_mbps = 0.0;
  bool should_lower_profile = false;
  std::string recommendation;
};

/**
 * @brief Manages persistent NDJSON storage and summaries of session quality records.
 */
class NetworkQualityHistory {
public:
  explicit NetworkQualityHistory(std::string storage_path);
  bool load();
  bool save() const;
  void record_session(const SessionQualityRecord &record);
  std::vector<SessionQualityRecord> recent_sessions(size_t limit) const;
  QualitySummary summarize(size_t window = 5) const;

private:
  std::string storage_path_;
  std::vector<SessionQualityRecord> records_;
};

}  // namespace netq
