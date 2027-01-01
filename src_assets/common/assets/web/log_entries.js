/**
 * Parse log output into complete, timestamp-prefixed entries.
 *
 * @param {string} text Raw log output.
 * @returns {Array} Entries with their original index, text and severity.
 */
export function parseLogEntries(text) {
  const timestamp = /^\[\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}\.\d{3}\]:/gm;
  const starts = Array.from(text.matchAll(timestamp), match => match.index);
  const boundaries = [0, ...starts.filter(index => index !== 0), text.length];
  const entries = [];

  for (let i = 0; i < boundaries.length - 1; i++) {
    const raw = text.slice(boundaries[i], boundaries[i + 1]).trimEnd();
    if (!raw) continue;

    // Only the severity at the start of an entry is authoritative.
    const match = raw.match(/^\[\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}\.\d{3}\]:[ \t]*(Verbose|Debug|Info|Warning|Error|Critical|Fatal):/i);
    let level = match ? match[1].toLowerCase() : '';
    if (level === 'critical') level = 'error';
    const color = level === 'verbose' ? 'debug' : level || 'info';
    entries.push({ index: entries.length, raw, level, cssClass: 'log-line-' + color });
  }

  return entries;
}

/**
 * Filter complete log entries, keeping all continuation lines of a match.
 *
 * @param {Array} entries Parsed log entries.
 * @param {string|null} query Case-insensitive search text.
 * @param {string} level Severity, or an empty string for all levels.
 * @returns {Array} Matching entries in their original order.
 */
export function filterLogEntries(entries, query, level) {
  const text = (query || '').toLowerCase();
  return entries.filter(entry =>
    (!level || entry.level === level) &&
    (!text || entry.raw.toLowerCase().includes(text))
  );
}
