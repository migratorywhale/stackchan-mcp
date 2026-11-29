# Outing Mode

The user-facing name is now "出门模式" (outing mode), formerly "摆摊模式"
(booth mode). The MCP identifier and `/booth` routes remain unchanged. The input
policy now distinguishes `normal`, `muted`, and `touch_only`; the latter requires
matching firmware. Existing boolean callers keep their original semantics.

Full mute makes the body output-only for audio. Touches give local happy-face
and head feedback when playback is idle; they do not start recording or generate
host pet notifications. The speaker still works. Input can come from the existing
phone frontend instead of the body's microphone. Camera behavior is unchanged.

Touch-only input keeps the **hardware microphone OFF while idle**. Deliberate
touch starts one usual bounded recording, after which the hardware microphone
turns OFF again. It does not permit ambient, VAD, or wake-triggered capture.
The speaker and photo/camera behavior are unaffected. This is a firmware capture
policy, not a host wake-word filter or a permanently running microphone whose
recordings are discarded.

An independent task closes the touch capture hardware at the configured duration
limit even if synchronous HTTP blocks the main loop. Shutdown uses the audio gate;
WAV finalization stays on the main loop. Capture admission and recovery observe
the lease under the same gate, so an expired recording is finalized once and
cannot implicitly restart the microphone.

## Control

The MCP tool `stackchan_booth_mode` accepts optional `enabled` and `mode`
parameters, mutually exclusive when setting a value:

- Omit both to read status without changing anything. Legacy `enabled=null`
  still queries. A supplied `mode` must be one of the three strings, not null.
- `enabled=true` stops body microphone capture and clears its current recording,
  pre-trigger buffer, asynchronous capture frame and stored WAV.
- `enabled=false` restores normal touch/VAD capture. If speech is still playing,
  microphone recovery waits until playback finishes.
- `mode="muted"` is the explicit full-mute policy, equivalent to `enabled=true`.
- `mode="normal"` is equivalent to `enabled=false`.
- `mode="touch_only"` allows only the deliberate bounded touch recording above.
- Unknown modes and mixed non-null `enabled`/`mode` are rejected before network
  access. The host never translates an unsupported mode into a boolean fallback.

Both direct HTTP and outbound transport use `GET /booth` and `POST /booth`.
POST requires exactly `{"enabled":true}`, `{"enabled":false}`, or
`{"mode":"normal"}`, `{"mode":"muted"}`, `{"mode":"touch_only"}`. Do not mix
`enabled` and `mode` in an HTTP body or supply extra fields. `GET /booth` remains
a non-mutating status query. State responses retain `success`, `persisted`, and
`mic_running`, with these policy fields:

| `input_mode` | `booth_mode` | `capture_allowed` | `continuous_capture_allowed` | `touch_capture_allowed` |
| --- | --- | --- | --- | --- |
| `normal` | false | true | true | true |
| `muted` | true | false | false | false |
| `touch_only` | true | true | false | true |

`booth_mode=true` now means a non-normal policy, **not necessarily full mute**.
`capture_allowed=true` is permission to capture, not evidence that the microphone
is running continuously. `mic_running` may be true during a deliberate touch-only
recording; normal capture may also be temporarily stopped for playback.
The existing `/mode` endpoint remains a recording-buffer reset, not this switch.

The tool sets an explicit value; it does not toggle or automatically retry a
write. A lost response does not prove the setting was unchanged. Query it before
deciding what to do next. Legacy queries/boolean writes can still be confirmed
against complete legacy status from older booth firmware. Any explicit `mode`
write requires the new `input_mode` and both specific capture-permission fields,
with consistent values and confirmed persistence. An error, incomplete response,
or legacy response never confirms a new mode, even if HTTP status is 200. The
host retains the response for diagnosis and performs no fallback or retry.

### Host Recording Polling

The MCP listener and host voice bridge share `capture_ready_recording`. A ready
recording explicitly marked as touch in touch-only mode reaches the usual download/transcription path despite
`booth_mode=true`; neither `continuous_capture_allowed=false` nor an idle
`mic_running=false` blocks delivery. Muted status, explicit denied capture, unknown
input modes, an absent or non-touch source in touch-only mode, and a legacy
`booth_mode=true` block download and transcription even
if `ready=true`. Older status without any policy fields retains normal behavior.
The host does not start capture as a side effect of polling. Firmware remains
responsible for capture-source admission, buffer clearing, and enforcing policy
when a mode changes between the status read and `GET /audio`.

### Outbound Priority Admission

The relay reserves at most one pending explicit `POST /booth` full mute
(`{"enabled":true}` or `{"mode":"muted"}`). While the current request finishes, new polling and other
commands receive the usual not-queued 409, so polling cannot win the next slot
repeatedly. The complete current response, including any audio binary payload,
must arrive before full mute is sent. This is priority admission, not
preemption of an in-flight transfer or a firmware command queue.

Priority is per request, not per multi-request utterance. With legacy segmented
PCM playback, the current segment finishes but later segments can receive 409
and the speech client may abort the rest of that utterance. A full-mute request
does not cancel audio that the device has already accepted.

Upload, waiting and execution share the existing 20-second command deadline.
A waiting enable expires or fails when its caller disconnects or its device
connection changes. It is never persisted or replayed after reconnect. There
is no new retry of a dispatched write. Queries, `enabled=false`, `mode="normal"`,
and `mode="touch_only"` do not wait for mute priority, and an offline device still
cannot receive the command. Mixed or extra-field bodies do not get priority.
Non-mute bodies that arrived busy remain rejected even if the active request
finishes while that body uploads.

Authenticated relay status now includes `pending_path` and
`booth_priority_reserved` to distinguish transport contention from microphone
state. Only the fixed route path is exposed, not request bodies or audio.

The full-mute firmware accepts an enable while recording and
cancels local capture when it executes. A transport reservation cannot resolve
an offline link or force a blocked firmware handler to finish; the existing
partial-transition and persistence checks still apply. Relay admission does not
add firmware support for a new input policy.

## Persistence And Failure Behavior

The policy is stored in device NVS; it survives reboot and power changes. Legacy
firmware stores the boolean as `sc_booth/enabled`; firmware migration must retain
an existing full mute. A new device with no setting retains normal behavior. An unreadable
or invalid setting blocks capture until it can be explicitly set successfully.
The microphone initialization, capture, touch-admission and post-playback recovery
paths all obey the setting. Playback finishing must not unmute full mute or start
continuous capture in touch-only mode.

Full mute blocks software capture even if stopping hardware or saving NVS fails,
but returns failure in that case. The main loop retries a failed microphone stop.
Cleanup waits for the audio gate even after the running flag is cleared, so a
concurrent playback shutdown cannot leave a late capture frame behind. Queries
also report an incomplete transition until that cleanup finishes.
Do not report a completed durable mute unless `booth_mode=true`, `persisted=true`,
`capture_allowed=false` and `mic_running=false`. New status must also identify
`input_mode="muted"` and deny both continuous and touch capture. A touch-only
policy response is not a full-mute confirmation or proof of hardware mic-off
outside a recording. Disabling is not applied when
the persistence write fails. Repeating an already-persisted setting does not
rewrite NVS.

Audio already downloaded by a host before enabling cannot be recalled by this
device setting. Outing mode does not delete conversation history or change the
phone microphone. It also does not fix the cause of a sensor false activation.

## Validation And Rollback

Native tests exercise the real booth/microphone implementation with hardware and
NVS stubs: capture cancellation, cleared buffers, touch/VAD guards, reboot,
playback recovery, persistence failure, and audio-gate failure. Separate tests
exercise real touch handling for local-only feedback and normal-mode regression.
Python tests cover legacy and mode-based MCP/client validation, old-firmware
rejection, recording delivery/denial, and full-mute-only relay priority. They mock
device transports and transcription; they do not validate physical mic behavior.

Before enabling on a real body, provision and build the matching firmware, reload
host services only when idle, then verify query -> enable -> touch/no recording ->
speech/no mic restart -> reboot/still muted -> disable/normal recording. Public
example builds are compile checks, not provisioned firmware to upload.
For touch-only firmware, additionally verify idle mic OFF -> ambient/wake does
not record -> deliberate touch records once within the normal bound -> mic OFF
again -> transcript delivered -> playback/photo still work -> reboot retains
the policy. Host-only tests do not replace this firmware/hardware validation.

`enabled=false` or `mode="normal"` restores normal input. Older firmware may not
understand a saved policy and may start its microphone; do not roll firmware back
while relying on full mute or touch-only input for privacy.
