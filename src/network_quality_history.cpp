#include "network_quality_history.h"

#include <algorithm>
#include <fstream>
#include <iomanip>
#include <sstream>

namespace netq {

namespace {

std::string escape_json(const std::string &s) {
  std::ostringstream out;
  for (unsigned char c : s) {
    switch (c) {
      case '"':
        out << "\\\"";
        break;
      case '\\':
        out << "\\\\";
        break;
      case '\n':
        out << "\\n";
        break;
      case '\r':
        out << "\\r";
        break;
      case '\t':
        out << "\\t";
        break;
      default:
        out << static_cast<char>(c);
        break;
    }
  }
  return out.str();
}

}  // namespace

NetworkQualityHistory::NetworkQualityHistory(std::string storage_path)
    : storage_path_(std::move(storage_path)) {}

bool NetworkQualityHistory::load() {
  std::ifstream in(storage_path_);
  if (!in.is_open()) {
    return false;
  }
  records_.clear();
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty()) {
      continue;
    }
    // Simple NDJSON parser for local session history lines.
    SessionQualityRecord rec;
    auto extract_str = [&](const char *key) -> std::string {
      std::string pattern = std::string("\"") + key + "\":\"";
      auto pos = line.find(pattern);
      if (pos == std::string::npos) {
        return "";
      }
      pos += pattern.size();
      auto end = line.find('"', pos);
      if (end == std::string::npos) {
        return "";
      }
      return line.substr(pos, end - pos);
    };
    auto extract_num = [&](const char *key) -> double {
      std::string pattern = std::string("\"") + key + "\":";
      auto pos = line.find(pattern);
      if (pos == std::string::npos) {
        return 0.0;
      }
      pos += pattern.size();
      return std::strtod(line.c_str() + pos, nullptr);
    };
    rec.session_id = extract_str("session_id");
    rec.client_name = extract_str("client_name");
    rec.timestamp_utc = extract_str("timestamp_utc");
    rec.resolution = extract_str("resolution");
    rec.duration_sec = static_cast<uint64_t>(extract_num("duration_sec"));
    rec.packet_loss_pct = extract_num("packet_loss_pct");
    rec.latency_ms = extract_num("latency_ms");
    rec.jitter_ms = extract_num("jitter_ms");
    rec.bitrate_mbps = extract_num("bitrate_mbps");
    rec.fps = static_cast<int>(extract_num("fps"));
    records_.push_back(std::move(rec));
  }
  return true;
}

bool NetworkQualityHistory::save() const {
  std::ofstream out(storage_path_, std::ios::trunc);
  if (!out.is_open()) {
    return false;
  }
  for (const auto &rec : records_) {
    out << "{"
        << "\"session_id\":\"" << escape_json(rec.session_id) << "\","
        << "\"client_name\":\"" << escape_json(rec.client_name) << "\","
        << "\"timestamp_utc\":\"" << escape_json(rec.timestamp_utc) << "\","
        << "\"duration_sec\":" << rec.duration_sec << ","
        << "\"packet_loss_pct\":" << std::fixed << std::setprecision(2) << rec.packet_loss_pct << ","
        << "\"latency_ms\":" << std::fixed << std::setprecision(2) << rec.latency_ms << ","
        << "\"jitter_ms\":" << std::fixed << std::setprecision(2) << rec.jitter_ms << ","
        << "\"bitrate_mbps\":" << std::fixed << std::setprecision(2) << rec.bitrate_mbps << ","
        << "\"resolution\":\"" << escape_json(rec.resolution) << "\","
        << "\"fps\":" << rec.fps
        << "}\n";
  }
  return true;
}

void NetworkQualityHistory::record_session(const SessionQualityRecord &record) {
  records_.push_back(record);
}

std::vector<SessionQualityRecord> NetworkQualityHistory::recent_sessions(size_t limit) const {
  if (records_.empty() || limit == 0) {
    return {};
  }
  size_t count = std::min(limit, records_.size());
  return std::vector<SessionQualityRecord>(records_.end() - static_cast<long>(count), records_.end());
}

QualitySummary NetworkQualityHistory::summarize(size_t window) const {
  QualitySummary summary;
  auto recent = recent_sessions(window);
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

  summary.avg_packet_loss_pct = loss_sum / static_cast<double>(recent.size());
  summary.avg_latency_ms = lat_sum / static_cast<double>(recent.size());
  summary.avg_jitter_ms = jit_sum / static_cast<double>(recent.size());
  summary.avg_bitrate_mbps = bit_sum / static_cast<double>(recent.size());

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