# Network Quality History

A lightweight session-quality tracking module added to this Sunshine fork to compare streaming sessions over time.

## Tracked Metrics
- `packet_loss_pct`: Packet loss percentage during the session.
- `latency_ms`: Round-trip / response latency in milliseconds.
- `jitter_ms`: Delay variation (jitter) in milliseconds.
- `bitrate_mbps`: Average stream bitrate in Mbps.
- Session metadata: `session_id`, `client_name`, `timestamp_utc`, `duration_sec`, `resolution`, `fps`.

## Recommendation Rules
In `src/network_quality_history.cpp`, `summarize(window)` inspects the last `window` sessions (default `5`) and flags `should_lower_profile = true` if any average crosses:
- `avg_packet_loss_pct >= 2.0`
- `avg_jitter_ms >= 15.0`
- `avg_latency_ms >= 80.0`

## Storage Format
Sessions are stored as NDJSON (one JSON object per line) so appends and history comparisons stay fast and easy to export to JSON or CSV.