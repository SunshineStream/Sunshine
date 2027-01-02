import assert from 'node:assert/strict'
import { test } from 'vitest'
import { parseLogEntries, filterLogEntries } from '../../src_assets/common/assets/web/log_entries.js'

const warning = '[2026-12-30 12:00:00.000]: Warning: Encoder report\n  Device not ready\n  Retry scheduled'
const info = '[2026-12-30 12:00:01.000]: Info: Device ready'
const error = '[2026-12-30 12:00:02.000]: Error: Connection lost'

test('keeps timestamp, severity and all continuation lines in a text search', () => {
  const entries = parseLogEntries([warning, info, error].join('\n'))
  const matches = filterLogEntries(entries, 'NOT READY', '')
  assert.deepEqual(matches.map(entry => entry.raw), [warning])
  assert.equal(matches[0].level, 'warning')
  assert.equal(matches[0].cssClass, 'log-line-warning')
})

test('combines text search and exact severity while preserving order and indices', () => {
  const entries = parseLogEntries([warning, info, error].join('\n'))
  assert.deepEqual(filterLogEntries(entries, 'device', '').map(entry => entry.index), [0, 1])
  assert.deepEqual(filterLogEntries(entries, 'device', 'warning').map(entry => entry.raw), [warning])
  assert.deepEqual(filterLogEntries(entries, '', 'error').map(entry => entry.index), [2])
  assert.deepEqual(filterLogEntries(entries, 'device', 'error'), [])
  assert.deepEqual(filterLogEntries(entries, null, ''), entries)
})

test('recognizes native severity levels and the Critical alias without matching message text', () => {
  const levels = ['Verbose', 'Debug', 'Info', 'Warning', 'Error', 'Fatal', 'Critical']
  const entries = parseLogEntries(levels.map(level => '[2026-12-30 12:00:00.000]: ' + level + ': Example').join('\n'))
  assert.deepEqual(entries.map(entry => entry.level), ['verbose', 'debug', 'info', 'warning', 'error', 'fatal', 'error'])
  assert.deepEqual(entries.map(entry => entry.cssClass), ['log-line-debug', 'log-line-debug', 'log-line-info',
    'log-line-warning', 'log-line-error', 'log-line-fatal', 'log-line-error'])
  const embedded = parseLogEntries('[2026-12-30 12:00:00.000]: Info: nested [2026-12-30 12:00:00.000]: Fatal: example')
  assert.equal(embedded.length, 1)
  assert.equal(embedded[0].level, 'info')
})

test('keeps unstructured log output without classifying it as a severity', () => {
  assert.deepEqual(parseLogEntries(''), [])
  assert.deepEqual(parseLogEntries('  \n'), [])
  assert.deepEqual(parseLogEntries('Loading...'), [
    { index: 0, raw: 'Loading...', level: '', cssClass: 'log-line-info' },
  ])
  const entries = parseLogEntries('Startup diagnostic\r\n' + info + '\r\n')
  assert.deepEqual(entries.map(entry => entry.raw), ['Startup diagnostic', info])
  assert.deepEqual(filterLogEntries(entries, '', 'info').map(entry => entry.raw), [info])
})
