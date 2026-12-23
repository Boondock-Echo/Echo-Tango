# Daily log upload and legacy cloud builds

Normal ECHO and TANGO builds use `POST /api/v2/audio/upload` with piggybacked events.
Set `BOONDOCK_LEGACY_AUDIO_UPLOAD=1` to use `POST /api/v2/audio/s3` with no `events`
multipart field. Standalone events still use `/api/v1/events`. Authentication,
endpoint selection, recorder settings and the log/settings URLs are unchanged.

```sh
pio run -e ECHO-cloud
pio run -e TANGO-cloud
```

The default environments remain ECHO and TANGO. The flag is independent of device
hardware; use the appropriate firmware for the destination API. No automatic URL
fallback is performed. Both variants report beta.04a; keep their artifacts separate.

## Schedule and resource policy

- UTC midnight plus the last four hexadecimal MAC digits modulo 3600 seconds.
  A00000000FC0 is eligible at 00:07:12 UTC; 38182B724C9C at 00:26:52 UTC.
- Only completed daily logs are automatically uploaded. PUSHLOGS remains a manual
  upload of the current day's snapshot. Local log files are retained.
- NetworkTask services audio and events first. No new task, DMA buffer or full-file
  buffer. The existing 1024-byte upload buffer and SD bus are reused; reads use
  the existing retry/deadline helper and network writes use the audio uploader's
  nonblocking helper and 2048-byte/20-ms pacing. No SD lock is held during TCP I/O.
- Automatic transfers start only with no queued audio/events, valid time, SD,
  Wi-Fi/auth, an eligible endpoint, no live-audio pause and sufficient free heap.
  Initial gates: 8 KiB free DMA, 2 KiB largest DMA block, 32 KiB free internal heap.
  These are provisional test thresholds, not guaranteed allocation limits.
- Once started, one bounded file transfer may delay a newly completed audio clip.
  A busy queue defers log work; retries do not run in a tight loop. Very large
  logs need separate latency testing; the existing audio body deadline scales
  with file size. This implementation does not resume a partial HTTP body.
- NVS `logs/uploaded_day` is the last processed UTC epoch day. First use probes
  at most 30 previous dates, one per eligible 15-second service interval; after
  that, missed dates are processed oldest first even after reboot. Confirmed
  missing files advance the cursor; SD/HTTP failures do not. A failed upload
  retries after 5 minutes plus up to 59 seconds of MAC-derived jitter. A corrupt
  or permanently unreadable oldest log will block newer ones until repaired.
- Edge replaces the deterministic per-MAC/date log file on retry. A lost HTTP
  response or failed NVS commit can cause a repeat upload. Cloud overwrite
  semantics should be verified separately. No server-side API change is included.
- `log_upload_success` / `log_upload_failed` terminal events include file, byte
  size, elapsed time, HTTP status and reason. A log-specific HTTP failure does
  not mark the audio endpoint dead. Manual PUSHLOGS reports its CLI response.

## Test

```sh
python3 scripts/test_daily_log_upload.py
pio run -e ECHO -e TANGO -e ECHO-cloud -e TANGO-cloud
```

Hardware acceptance: check two devices with different MAC suffixes at midnight;
verify prior-day files on Edge, no current-day auto upload, no duplicate local
queue or audio gaps, stable DMA minimum/largest block, and uninterrupted audio
when a log is due. Repeat with Wi-Fi offline across midnight, reconnect, reboot,
HTTP failure and low-memory conditions. Check month/year boundaries, and verify
both cloud and Edge builds send audio to their respective URLs and events.

## Manual log uploads (beta.04b)

```
PUSHLOGS
PUSHLOGS today
PUSHLOGS yesterday
PUSHLOGS 2026-12-19
PUSHLOGS all
PUSHLOGS yesterday 3
PUSHLOGS all 3
```

The optional final number selects configured endpoint 0, 1, 2 or 3. `PUSHLOGS 3`
is shorthand for `PUSHLOGS today 3`. Dates and `yesterday` are UTC. `all` probes
calendar months starting in January 2021 (the valid-clock floor), skips missing
months, and then probes one daily log at a time, including today's snapshot.
It does not upload unsynced/startup logs. Only one manual job can be queued;
manual jobs are not persisted across restart. No local logs are removed.

The CLI acknowledges **queued**, not delivery. NetworkTask services audio and
normal events first; the same audio queue, SD, pause, and memory gates apply as
for automatic uploads. For explicit targets, normal auth/endpoint availability
and pending normal events are not prerequisites. Uploads still wait for the
pending audio queue to clear. A missing individual log or an actual SD/HTTP
failure ends the manual job; `all` skips missing days, but stops on an error.
Check `log_upload_success`/`log_upload_failed` (manual=true, endpoint=-1 for
normal selection) and `log_upload_job_complete`/`log_upload_job_failed` with
`uploaded` count. The automatic NVS cursor is unaffected. `all` may take time
when a device has many logs; one directory/date probe per 500 ms eligible
service interval, and one transfer at a time.

The selected host and port must already be configured, but its normal upload
flag can remain disabled. No automatic fallback to another endpoint occurs for
an explicit target. It sends `log_upload_requested` to `/api/v1/events` with no
Authorization header, uses the returned `token` or `new_token` only for this
manual job, and discards it from firmware RAM when the job finishes. Settings
and clock from that response are ignored. The server may retain the issued
credential until expiry; no revocation is attempted. Current Edge event API
can create a channel and issue a credential automatically. The explicit
connection bypasses normal cloud-path metrics and endpoint health state. The
normal device token is never sent to that target or replaced by its token.

The bootstrap uses HTTP/1.0, Connection: close, a 2 KiB header limit and a
1023-byte close-delimited JSON body limit (512-byte max token). This matches
small current Edge bootstrap responses; chunked/oversized responses are not
supported. Existing firmware uses plain HTTP: use only a trusted destination
and network. The same 1024-byte upload buffer is reused under uploadMutex;
no additional task, DMA buffer or full-file allocation is introduced. Small
transient String/JSON/socket allocations and stack usage must be measured on
both hardware variants. Existing automatic daily upload routing and legacy
cloud build flag are unchanged.

Run `python3 scripts/test_daily_log_upload.py` (host mocks, including a stub
for the ArduinoJson parser). Then build ECHO, TANGO and their cloud variants.
On hardware: leave endpoint 3 disabled, issue `PUSHLOGS yesterday 3`, verify
the bootstrap and file on that Edge and uninterrupted normal uploads. Check
failure with an unreachable target, current/past dates, month boundaries, all,
and memory/queue deferral. Check minimum DMA heap and NetworkTask stack.
