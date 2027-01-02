/**
 * @file src/network_quality_history.cpp
 * @brief Definitions for storing and summarizing per-session network quality metrics.
 */
#include "network_quality_history.h"

#include <algorithm>
#include <fstream>
#include <nlohmann/json.hpp>

namespace netq {

namespace {

using json = nlohmann::json;

json record_to_json(const SessionQualityRecord &rec) {
  return json {
    {"session_id", rec.session_id},
    {"client_name", rec.client_name},
    {"timestamp_utc", rec.timestamp_utc},
    {"duration_sec", rec.duration_sec},
    {"packet_loss_pct", rec.packet_loss_pct},
    {"latency_ms", rec.latency_ms},
    {"jitter_ms", rec.jitter_ms},
    {"bitrate_mbps", rec.bitrate_mbps},
    {"resolution", rec.resolution},
    {"fps", rec.fps},
  };
}

bool json_to_record(const json &obj, SessionQualityRecord &rec) {
  if (!obj.is_object()) {
    return false;
  }
  rec.session_id = obj.value("session_id", "");
  rec.client_name = obj.value("client_name", "");
  rec.timestamp_utc = obj.value("timestamp_utc", "");
  rec.duration_sec = obj.value("duration_sec", uint64_t {0});
  rec.packet_loss_pct = obj.value("packet_loss_pct", 0.0);
  rec.latency_ms = obj.value("latency_ms", 0.0);
  rec.jitter_ms = obj.value("jitter_ms", 0.0);
  rec.bitrate_mbps = obj.value("bitrate_mbps", 0.0);
  rec.resolution = obj.value("resolution", "");
  rec.fps = obj.value("fps", 0);
  return true;
}

}  // namespace

NetworkQualityHistory::NetworkQualityHistory(std::string storage_path):
    storage_path_(std::move(storage_path)) {}

bool NetworkQualityHistory::load() {
  std::ifstream in(storage_path_);
  if (!in.is_open()) {
    return false;
  }

  std::vector<SessionQualityRecord> parsed;
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty()) {
      continue;
    }
    const auto obj = json::parse(line, nullptr, false);
    if (obj.is_discarded()) {
      return false;
    }
    SessionQualityRecord rec;
    if (!json_to_record(obj, rec)) {
      return false;
    }
    parsed.push_back(std::move(rec));
  }

  if (in.bad()) {
    return false;
  }

  records_ = std::move(parsed);
  return true;
}

bool NetworkQualityHistory::save() const {
  std::ofstream out(storage_path_, std::ios::trunc);
  if (!out.is_open()) {
    return false;
  }
  for (const auto &rec : records_) {
    out << record_to_json(rec).dump() << '\n';
  }
  out.close();
  return !out.fail();
}

void NetworkQualityHistory::record_session(const SessionQualityRecord &record) {
  records_.push_back(record);
}

std::vector<SessionQualityRecord> NetworkQualityHistory::recent_sessions(size_t limit) const {
  if (records_.empty() || limit == 0) {
    return {};
  }
  const size_t count = std::min(limit, records_.size());
  return std::vector<SessionQualityRecord>(records_.end() - static_cast<std::ptrdiff_t>(count), records_.end());
}

QualitySummary NetworkQualityHistory::summarize(size_t window) const {
  QualitySummary summary;
  const auto recent = recent_sessions(window);
  summary.session_count = recent.size();
  if (recent.empty()) {
    summary.recommendation = "No prior sessions recorded; start with default profile.";
    return summary;
  }

  double loss_sum = 0.0;
  double lat_sum = 0.0;
  double jit_sum = 0.0;
  double bit_sum = 0.0;
  for (const auto &r : recent) {
    loss_sum += r.packet_loss_pct;
    lat_sum += r.latency_ms;
    jit_sum += r.jitter_ms;
    bit_sum += r.bitrate_mbps;
  }

  const auto count = static_cast<double>(recent.size());
  summary.avg_packet_loss_pct = loss_sum / count;
  summary.avg_latency_ms = lat_sum / count;
  summary.avg_jitter_ms = jit_sum / count;
  summary.avg_bitrate_mbps = bit_sum / count;

  if (summary.avg_packet_loss_pct >= 2.0 || summary.avg_jitter_ms >= 15.0 || summary.avg_latency_ms >= 80.0) {
    summary.should_lower_profile = true;
    summary.recommendation = "Elevated loss/jitter/latency detected; lower bitrate or switch to a lower resolution profile.";
  } else {
    summary.should_lower_profile = false;
    summary.recommendation = "Connection quality is stable for current stream profile.";
  }
  return summary;
}

}  // namespace netq
