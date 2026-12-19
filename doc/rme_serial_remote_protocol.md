# RME Out-of-Band Serial Control Protocol

## Serial print checks

9.2.0-RME advertises `preflight=1` in the live `RME_SESSION` on serial
printers. `wastebin=1` means the printer also predicts bucket overflow.
Keep the OctoPrint job on hold throughout. Do not send the file to inspect
it. These commands transfer preview metadata only, not executable G-code:

```text
@RME PREFLIGHT BEGIN id=12 count=2 used=5 changes=275 mapping=1
RME_PREFLIGHT id=12 state=loading next=0
@RME PREFLIGHT LINE id=12 n=0 data=M862.4%20P9.2.0
@RME PREFLIGHT LINE id=12 n=1 data=M862.1%20T2%20P0.4
@RME PREFLIGHT SHOW id=12
@RME PREFLIGHT QUERY id=12
```

Use a new positive 31-bit ID per job. `count` is the number of ordered
declarations (0–200); `used` is a nonzero logical-tool bitmask (5 = T0 and
T2), `changes` is an optional total transition count (0–65535), and
`mapping=1` promises a native tool review before preparation. Send only
M115 U and M862.1–M862.6 declarations, stripped of comments, numbering and
checksums, up to 80 printable ASCII bytes each before percent encoding.
Resume at `next` after a lost response; the trailing `ok` is not approval.

For `RME_PREFLIGHT id=12 state=warning`, for example, respond with
`@RME PREFLIGHT RESPOND id=12 stage=warning action=print`. Decisions are
bound to the ID and current phase. An LCD response or higher priority
dialog can supersede an in-flight web response. Use QUERY to reconcile.

| State | Actions |
| --- | --- |
| update | continue (same informational timeout as media preview) |
| warning, mapped_warning | print or abort |
| fatal, mapped_fatal | abort only |
| bucket | empty, print (keep monitoring), ignore (this print only) |
| parking | wait for the printer to present the emptying prompt |
| empty | done, after physically emptying the bucket |
| ready | proceed with review or preparation |
| cancelled | cancel the host job |

After ready, use the same ID and `checked=1` on REVIEW BEGIN (if promised)
and SESSION PREPARE. A web REVIEW SUBMIT can return a mapped compatibility
prompt; wait for REVIEW submitted and COMMIT the same revision before
PREPARE. The native mapper checks the user's LCD selection itself. Wait for
PREPARE and RELEASE confirmations before releasing the file. Use
`@RME PREFLIGHT CANCEL id=12` to abandon a pending check, also cancelling
any active review. Do not fall back to an unchecked start after an error.
Older firmware retains the unextended flow.

## Confirmed serial reprint

The serial Finished/Canceled screen keeps Settings (filtration), Reprint and
Continue available. Continue acknowledges the result; it never resumes a
canceled job. Reprint asks the operator to clear the bed, defaulting to No.
Confirmation queues `M118 A1 action:rme_retry` on the firmware thread, emitting
`// action:rme_retry` for RME Compatibility. This is a full restart request,
not a resume request or a firmware-side replay of a media file.

The matching plugin accepts only a locally streamed job observed on the current
connection that has reached Done/Failed/Cancelled. Its origin, selected path,
size and date must still match. Active/paused/transitional jobs, locks,
disconnections and file/firmware transfers reject the request. Duplicate
requests are coalesced and successful requests consume eligibility. OctoPrint's
normal `start_print()` path runs startup G-code and mapping/preflight again.
Refusals are reported in the web UI and with an M117 status message; the result
screen stays open. Hosts without this handler cannot restart serial files from
the printer's Reprint button.

## Live print controls (capability `RME_MACHINE tune=1`)

### Chamber cooling and filtration

Compatible snapshots add `material_cooling` (standard XBuddy chamber hardware),
`print_filter`, and `post_filter` (filtration-capable hardware), each 0/1. Omitted
fields mean unsupported, not Off. Set one saved field per command:
`@RME CHAMBER SET material_cooling=1`, `@RME CHAMBER SET print_filter=1`, or
`@RME CHAMBER SET post_filter=1`. A live RME session and unlocked printer are
required. Invalid/extra arguments cannot partially change settings. Read back
with the existing `@RME TUNE QUERY`; no additional polling loop is needed.

Material-aware cooling defaults Off to preserve saved behavior. On permits normal
chamber cooling only when the fans are already enabled for PLA/PETG/PET/FLEX/TPU/TPE, and suppresses it for ABS/ASA/HIPS,
other polymers, and unknown materials during the print (including pauses).
Local files consider all used materials. The plugin inspects the streamed job's
complete slicer material list (including unknown entries), then sends
`@RME CHAMBER JOB allow_cooling=0|1` after the serial print-start boundary and
before sliced movement. This runtime-only permission never enables disabled
fans. Missing metadata denies normal cooling. Once forbidden material is reported
or observed, the restriction is latched until the next serial job; switching back
to PLA cannot undo it. Old hosts without this job manifest remain fail-closed.
Stale local-file metadata is never used for serial jobs. User profiles inherit
their configured base material. This is not a filament-identification sensor:
loaded-tool assignments must match the actual filament.

The independent filter fan retains its existing filtration and temperature
controls. DIY filters sharing chamber fans retain their required filtration
airflow. Emergency thermal cooling always overrides material restrictions.
Idle and post-print behavior are unchanged. Firmware controls are also available
under Temperature & Fans > Chamber Filtration, with print/post-print options
before filter-maintenance items. The plugin exposes the same saved switches in
its settings and disables them on firmware that omits the corresponding fields.

### Lighting and other live controls

Lighting extension: `RME_TUNE` includes `lcd` (-1 unsupported, 0 off, 1 on),
`screen_print`, `chamber_print`, and `status_print` percentages (-1 unsupported).
`@RME LIGHT LCD value=0|1` independently controls the LCD on side-strip machines.
Off lasts until local activity/door wake or explicit On. On wakes the saved
Active LCD brightness for 30 seconds before normal policy resumes. Neither
changes chamber mode or saved brightness. Local print LCD brightness changes
clear LCD Off. Single-channel `@RME LIGHT TEMP screen=35`, `chamber=50`, or
`status=20` leaves omitted channels unchanged. Chamber On/Locked honor both
internal and external Active-profile enable flags. Clients hide unsupported
controls based on these fields; no additional polling is needed.

`@RME TUNE QUERY` streams one `RME_TUNE` snapshot with `speed` (percent),
`stealth` (0/1), `light` (-1 unsupported, 0 off, 1 timed on, 2 locked on),
and `F0` through the available virtual-slot flow factors. A `RME_TOOLMAP`
snapshot follows on mapping-capable printers. Poll at most every two seconds
with only one outstanding request; do not append snapshots to event history.

Use `M220 S<percent>`, `M221 T<slot> P1 S<percent>`, and `M9140`/`M9150`
for speed, physical-slot flow and stealth off/on. Without `P1`, M221 retains
logical-tool mapping. These use the normal serialized G-code queue.
`@RME LIGHT MODE value=0|1|2` selects Off/On/Locked through the shared light
controller without allocating a GUI request. On expires after the configured
activity timeout; Locked does not expire. These runtime modes do not rewrite
saved light profiles and are cleared by session release, reboot, or a local
brightness override. Printer Tune exposes the same mode and current tool map.
Mode changes and timed On expiry restart the shared LCD/idle-status countdown
and release legacy host active holds. Locked locks only chamber output; it does
not lock the screen or idle status LEDs on. Printing, door-open and operation
holds retain their normal priority. Read-only polling does not reset the timer.
Off is cleared by a door transition or local activity/event, restoring the
normal Active light profile. It is not a persistent lockout of activity lighting.
Mapping remains read-only during a job. Tool labels on the LCD are one-based;
G-code tool indices and wire-format slots are zero-based.

Read back actual state rather than optimistically applying browser changes.
Disable controls on stale status, printer lock, disconnect, or transport
ownership by firmware/file transfer. Do not start a second serial writer.

RME 6.5.7 and 6.6.3 expose a serial-local control channel for host plugins. It
is intentionally separate from G-code: every frame starts with `@RME`, is
consumed in the serial receiver, and is never placed in the motion-command
queue. This lets a host query or control the UI while `M109`, `M190`, probing,
MMU work, or another foreground G-code is blocking.

Use the printer host's normal serialized transport. A plugin must not open a
second writer on the same port. When OctoPrint adds `N...*checksum` framing,
RME validates and advances that sequence before dispatching the `@RME` payload.
Every accepted frame receives `ok`. Plugins detect support with the read-only
`@RME MACHINE QUERY` handshake.

## Session and event subscription

Session snapshots include `pause_phase=none|pausing|paused|resuming`. This
distinguishes a completed, ordinary pause from parking or tool restoration:
`printer_state=PAUSED` alone also covers transitional states and is not proof
that the printer can resume. Older firmware omits `pause_phase`.

During a serial pause, ordinary queued job commands are retained until tool
restoration completes. Serial reception and priority recovery dispatch remain
live, including at full job-FIFO capacity. A numbered ordinary command which
cannot fit is not accepted: the accepted-line watermark is restored and a
`Resend:` request is emitted. Unnumbered overflowing ordinary commands are
explicitly rejected. Recovery frames may be sent unnumbered using the host's
serialized transport, without consuming the job's numbered sequence. Never
open another serial writer.

The plugin periodically queries authoritative state over that priority path,
reconciles a completed firmware pause without replaying M601 or waiting behind
the held job FIFO, and suppresses host pause/resume/cancel motion macros: the
firmware owns tool parking and restoration. A late host G0/G1 or G2/G3 asking
for extrusion with no selected tool is rejected before planning, not treated
as a firmware invariant failure. Neither recovery nor state reconciliation
automatically overrides a printer recovery dialog.

Open a protocol session before relying on structured asynchronous events:

```text
@RME SESSION OPEN events=31 legacy=0
@RME SESSION QUERY
@RME SESSION KEEPALIVE
@RME SESSION CLOSE
```

`events` is a bit mask: progress `1`, error `2`, workflow lifecycle `4`,
informational notification `8`, and configuration changes `16`. `31`
subscribes to all event classes; the former `15` value remains valid for older
handlers that do not consume the change stream.
`legacy=0` replaces only legacy `//action:notification` output while the
session is active. Send `KEEPALIVE` at least every 10 seconds. The 30-second
session lease closes automatically after a host disconnect, restores legacy
notifications, and disables remote UI input. `QUERY` reports the lease state
but does not renew it. Standard `ok`, `busy`, resend requests, temperature/status
reports, and `//action:pause`, `paused`, `resume`, `resumed`, and `cancel`
remain on their established Marlin/OctoPrint paths. Use `legacy=1` while
developing a handler that wants both representations. A reboot always closes
the volatile session.

The session lease is deliberately independent of printer activity. `OPEN`,
`KEEPALIVE`, `QUERY`, and other read-only RME frames do not wake the display or
lights, refresh the serial-print idle timer, or keep the printer active. Only
an actual remote UI input or requested machine action counts as activity.

Events have a monotonically increasing per-session sequence number:

```text
RME_EVENT seq=1 type=workflow workflow=tool_change state=open message="Tool change in progress"
RME_EVENT seq=2 type=progress workflow=mmu state=active progress=50 message="MMU loading filament"
RME_EVENT seq=3 type=error workflow=mmu state=waiting code=mmu_error message="FINDA FILAM. STUCK"
RME_EVENT seq=4 type=progress workflow=mmu state=feeding_to_nozzle code=feeding_to_nozzle progress=75 message="MMU loading filament"
RME_EVENT seq=5 type=workflow workflow=chamber_vent state=open progress=100 message="Chamber vent open"
RME_EVENT seq=6 type=progress workflow=filtration state=active code=post_print progress=60 message="Post-print filtration"
```

The sequence lets a handler detect missed records. Query the active dialog
after reconnecting or after a sequence gap; events are intentionally not
replayed from firmware RAM. Generic notification/progress events report the
real device state (`idle`, `printing`, `paused`, `busy`, `attention`, and so
on). Session replies use `RME_SESSION lease=1 printer_state=IDLE`: `lease`
reports only that the communications channel is open, while `printer_state`
reports the actual machine state. The former ambiguous `active` key is no
longer emitted.

### INDX loadcell filament and flow errors

After a valid INDX pressure calibration, optional loadcell filament policies
and the always-on calibrated flow limit publish distinct error workflows before
opening the common Continue/Unload/Abort recovery FSM:

```text
RME_EVENT seq=20 type=error workflow=filament_runout state=waiting code=runout message="Loadcell detected filament runout"
RME_EVENT seq=21 type=error workflow=filament_movement state=waiting code=not_moving message="Loadcell detected filament not moving"
RME_EVENT seq=22 type=error workflow=extrusion_flow_limit state=waiting code=flow_limit message="Extrusion flow-pressure limit detected"
```

These workflow/code pairs are stable and mutually distinct. Plugins should
route on them rather than parsing `message` or translated GUI text. The later
load/unload progress belongs to the shared recovery implementation; it does not
change or clear the original cause. Retain the cause until recovery closes or
the print aborts. `M591 S` controls the runout detector, `M591 U` controls the
movement-collapse detector, and neither setting disables flow-limit detection.

## Configuration change stream

After opening a session with event bit `16`, firmware announces accepted local
and host-side mutations without requiring periodic polling:

```text
RME_CHANGE seq=7 revision=12 domain=manufacturer key=custom origin=local
RME_CHANGE seq=8 revision=13 domain=theme key=colors origin=host tx=481
```

`revision` increases for every announced mutation during the boot. `seq`
shares the normal per-session event sequence, so either a sequence gap or a
nonconsecutive configuration revision means the host must refresh its snapshots.
`domain` selects the existing authoritative query (`MANUFACTURER`, `FILAMENT`,
`THEME`, `LIGHT`, or `LOCK`), and `key` narrows the changed portion. `origin`
is `local` for front-panel/firmware changes and `host` for an accepted RME
mutation. A host may append `tx=<nonzero u32>` to a mutating RME command; the
same value is echoed on its change record so the initiating client can match
the acknowledgement without suppressing updates for other clients.
The accepted range is `1..4294967295`. RME parses it as an unsigned value, so
IDs above `2147483647` remain intact. Outside the file service's explicitly
advertised windows, wait for `ok` before issuing another persistent mutation;
an earlier `RME_CHANGE` is state notification, not transmit credit.

Take a complete snapshot at startup, reconnect, session expiry, or sequence/
revision loss. During a healthy session, apply `RME_CHANGE` and refresh only
its named domain; do not continuously poll settings. A change event is emitted
after persistent storage accepts the mutation. Unknown/rejected commands do
not advance the revision.

## UI control

Remote input is disabled after every boot and whenever the UI locks. Enable it
for the current connection before sending input:

```text
@RME UI ENABLE 1
@RME UI ENCODER 1
@RME UI ENCODER -1
@RME UI CLICK
@RME UI BACK
@RME UI HOME
```

Encoder values are clamped to -100 through 100 and zero is rejected. Commands
are transferred through a bounded single-producer/single-consumer mailbox and
applied only by the GUI task. Firmware-owned print, calibration, filament, and error
FSMs continue updating while locked; locking suppresses user input, not screen
state transitions.

## UI lock

```text
@RME LOCK QUERY
@RME LOCK NOW
@RME LOCK UNLOCK pin=1234 digits=4
@RME LOCK SET pin=1234 digits=4 timeout=300 serial=1 enabled=1
```

The PIN is never returned. `digits` accepts 4 through 9. `timeout` is seconds;
`serial` controls serial unlocking and `enabled` controls the persistent lock
feature. While locked, queries and a valid PIN unlock remain available, while
remote UI input and configuration mutation are rejected.

## Theme and lighting

On every application startup, including startup into retained-crash handling,
firmware temporarily reports/drives the lighting state as `active` for up to 30
seconds so the display remains readable. Printing takes precedence. Explicit
activity, idle control, or expiry hands control back to the normal saved
lighting timers; the startup window is not RME session activity and RME query
or keepalive commands do not extend it.

```text
@RME THEME QUERY
@RME THEME SET primary=#3366CC progress=#00AA55 warning=#FFAA00 error=#DD2222 image=#101018
@RME LIGHT QUERY
@RME LIGHT HOLD active=1 tx=123
@RME LIGHT HOLD active=0 tx=124
@RME LIGHT TEMP screen=0 chamber=0 status=0
@RME LIGHT SET screen=0x0014643C chamber=0x00146464 status=0x00146464
```

Colors accept `#RRGGBB` or an integer value. Persistent `LIGHT SET` values pack
four percentage bytes in `0xDDIIAAPP` order: deep idle, idle, active, and
printing. Each byte is 0 through 100. `LIGHT TEMP` applies volatile per-print
overrides and does not change saved settings. Sending an ordinary chamber-light
brightness command retains RME's wake-only behavior; plugin configuration uses
the explicit frames above.

Persistent screen values use the same validation as the printer UI and settings
restore path. Deep Idle and Idle accept 0 through 100; Active and Printing are
clamped to the readable 15 through 100 range. Values above 100 are clamped to
100. `LIGHT QUERY` therefore never reports an invalid saved screen matrix, and
startup also repairs invalid values retained by older firmware.

`LIGHT QUERY` is a versioned, complete snapshot. Its first `RME_LIGHT` record
retains the legacy `screen_persistent`, `chamber_print`, `screen_print`, and
`status_print` fields, and adds `schema=2`, channel support flags, and the saved
packed `screen`, `chamber`, and `status` matrices. Packed values are emitted as
unsigned decimal integers but have the same `0xDDIIAAPP` layout accepted by
`LIGHT SET`. Four `RME_LIGHT_STATE` records provide the decoded percentages:

```text
RME_LIGHT_STATE state=deep_idle screen=20 chamber=20 status=20
RME_LIGHT_STATE state=idle screen=20 chamber=20 status=20
RME_LIGHT_STATE state=active screen=100 chamber=100 status=100
RME_LIGHT_STATE state=printing screen=60 chamber=100 status=100
```

The snapshot also emits:

```text
RME_LIGHT_POLICY activity_timeout_s=120 event_timeout_s=300 off_timeout_s=120 door_holds_active=1 post_print_hold=1 status_finished_hold_s=300
RME_LIGHT_LIVE state=idle screen=20 chamber=20 print_screen=60 print_chamber=100 print_status=100 hold=0
```

On supported machines, `LIGHT HOLD active=1` is a volatile, session-owned
request to keep the lighting
controller in its saved Active state. It changes no saved brightness, timeout,
print-light, or external-light setting. `active=0` releases it immediately.
Physical UI or door activity, session close/replacement/timeout, disconnect,
restart, emergency stop, and print start/resume release the hold; printing
always takes precedence and the hold does not return when a print finishes.
Queries and keepalives do not create or extend a hold. A changed host request
emits `RME_CHANGE domain=light key=hold origin=host tx=<transaction>`; an
automatic release emits the same change with `origin=local`. Machines without
side/chamber lighting return `code=unsupported feature=hold`.

Unsupported channels are identified by the `*_supported=0` fields and use
zero for their saved matrix and `-1` for unavailable live/override values.
Plugins should query once after opening a session, cache this snapshot, and
query it again only after an `RME_CHANGE domain=light` notification (or after
reconnecting). A host-originated change includes its `tx` value, so the host
can acknowledge its own mutation without polling or creating a synchronization
loop.

## Filament preset synchronization

Loaded-filament reports keep material family and profile identity separate:

```text
loaded_filament T0 S"PLA" P"PLA-00D" O"grey" H"#808080" M"Polymaker"
```

`S` is always the authoritative polymer/material family (`PLA`, `PETG`, and
so on). It must never contain a custom profile identifier when that profile
has a base preset. `P` is the selected profile name and may therefore contain
an identifier such as `PLA-00D`. Connect and Link use the equivalent
`material` and `profile` JSON fields. Profiles without a configured base use
their profile name as the material fallback for legacy compatibility.

```text
@RME FILAMENT QUERY
@RME FILAMENT CREATE slot=0 name=PLAplus base=PLA nozzle=215 preheat=170 bed=60 heatbreak=45 chamber_min=15 chamber_max=38 chamber_target=20 filtration=0 abrasive=0 flexible=0 visible=1
```

`CREATE` and `SET` both update a persistent firmware user profile; `CREATE` is
provided for clearer host workflows. `QUERY` reports each built-in and user
slot with its complete supported parameter set. Every printer persists the
profile's authoritative material family: `base` selects a built-in family such
as `PLA` or `PETG`. The equivalent M865 field is `J`, for example
`M865 U0 N"PET-00L" J"PETG"`. This global support is deliberately limited to
material-family parsing, persistence, reporting, and material matching; it
does not enable INDX-only filament UI or calibration behavior on other models.
Non-INDX printers store the family in the existing filament-profile record, so
the config-store schema and startup layout remain unchanged. `brand` is
accepted as a compatibility alias for `base` because some hosts use that
label, but it must contain a built-in family such as `PLA`, `PETG`, or `ASA`,
not arbitrary vendor metadata. Hosts must not infer the material family from a
custom profile name.

When `SET`/`CREATE` changes a shared user preset, loaded tools referencing
that preset retain full per-tool snapshots of their previous profile. A catalog
slot being reused must not change a different tool's material, temperatures,
or flexible/filtration properties. Loading a replacement remains an explicit
`ASSIGN` or `M865 L` operation. Color and manufacturer are preserved separately.
For an eighth distinct spool (seven menu presets plus NEW), hosts can use
`M865 X R N"PLA-008" J"PLA" T215 P175 B60 G0 L7 O"#0073ff"`
to persist a per-tool profile without displacing a shared preset.

Loaded profile and material can also be assigned independently:

```text
@RME FILAMENT ASSIGN tool=2 profile=PET-00L material=PETG tx=42
RME_FILAMENT_ASSIGNED tool=2 material=PETG profile=PET-00L
RME_CHANGE domain=filament key=loaded origin=host tx=42
ok
```

Either `profile` or `material` may be omitted. Omitting `profile` updates the
family of the currently loaded customizable profile; omitting `material`
changes the selected profile without rewriting its stored family. A family
must name a built-in polymer preset, and assigning a conflicting family to an
immutable built-in profile is rejected. `SET`/`CREATE` accept `material` as the
preferred spelling and retain `base` and `brand` as compatibility aliases.
Consequently the response fields remain independent: `S`/`material` is never
filled from `P`/`profile` when an explicit family is stored.
`slot` is 0 through 7. Names are at most seven characters and contain no spaces.
Temperatures are degrees Celsius; use `-1` for an unset optional chamber bound.
Synchronized visible presets appear in the same local material selectors used
when loading filament and assigning loaded tools, and remain usable without a
serial host.

## Filament manufacturers

Manufacturer is independent spool metadata stored alongside loaded material
and color. Firmware provides 50 common manufacturers, ordered with
Prusa/Prusament, eSUN, Polymaker, SUNLU, Bambu Lab, Overture, and Atomic first,
plus eight persistent user-defined slots. RME matching is case-insensitive;
percent-encode spaces and other non-token characters.

The local load and MMU preload manufacturer pickers list built-ins and saved
custom entries and include **Add Manufacturer**. A newly entered unique name is
stored in the first free custom slot and selected for that load immediately.

```text
@RME MANUFACTURER QUERY
@RME MANUFACTURER CREATE slot=0 name=Local%20Filament
@RME MANUFACTURER ASSIGN tool=0 name=polymaker
@RME MANUFACTURER ASSIGN tool=0 name=none
@RME MANUFACTURER DELETE slot=0
```

`QUERY` emits `RME_MANUFACTURER builtin=<0|1> slot=<n> name=<encoded>` and
`RME_MANUFACTURER_LOADED tool=<n> name=<encoded|none>` records. The legacy
`M865 Q` report includes `M"manufacturer"`. On 6.6.3, `M865 Y<n> N"name"`
creates a custom entry for settings replay and `M865 K<tool> N"name"` assigns
one; these letters avoid colliding with upstream's existing visibility and
base-preset parameters. Existing M865 and RME operations are unchanged.

## USB CDC speed and compatibility

The printer connection is USB CDC rather than a baud-clocked UART. Firmware
advertises 1,000,000 as its preferred normal-mode rate; 115200, 250000, and
other legacy host selections remain compatible fallbacks and do not cap USB
packet throughput. Any line-coding rate other than 57600 selects normal Marlin
communications; 57600 remains reserved for diagnostic USB logging. RME,
numbered G-code, M20-M32, `ok`/resend, and older hosts remain supported. Larger
multi-packet CDC RX/TX FIFOs absorb file and firmware transfer bursts.
For example, a parked INDX reports:

```text
RME_SESSION lease=1 printer_state=IDLE active_tool=none legacy=0 preferred_baud=1000000 fallback_baud=250000,230400,115200
```

`RME_SESSION` replies advertise `preferred_baud=1000000` and a comma-separated
fallback list. They also include `active_tool=<logical-index|none>`. The value
is read from the live tool-selection state on every `OPEN`, `QUERY`, and
`KEEPALIVE`; `none` explicitly means that every tool is parked. Hosts must
clear any cached active tool when they receive `active_tool=none` and must not
interpret Marlin's internal no-tool sentinel as another tool. Older handlers
may ignore these appended fields.

## Machine discovery

`RME_MACHINE mesh_area=1` advertises file-derived adaptive probing support
(non-MINI October 2026 builds). With an unlocked active serial job and RME
session, `@RME MESH SET x=<mm> y=<mm> width=<mm> height=<mm>` stages a finite,
positive-size rectangle inside the bed envelope. The next G29 P1 consumes it;
an already running probe is unaffected. Hosts should send it immediately
before the file's ordinary G29 P1 and leave explicit probe rectangles alone.
End/cancel clears pending bounds. See [adaptive meshing](rme_adaptive_mesh.md)
for replies, analysis limits and fallback behavior. This command is volatile,
not a stored printer setting.

```text
@RME MACHINE QUERY
```

The response is split into `RME_MACHINE`, `RME_ENVELOPE`, and `RME_LIMITS`
records. It reports physical hotend and logical-tool counts, whether the machine
uses a single nozzle, the zero-origin slicer-usable XYZ build volume, and the
currently configured maximum XYZ feedrates used by OctoPrint's printer profile.
`RME_ENVELOPE` deliberately excludes homing overtravel, dock, purge, cleaner,
and other service-only coordinates; for example, CORE One reports 250 mm in X
even though its toolhead can travel farther. Firmware-only acceleration tuning
remains local.
For INDX, `hotends` and `tool_capacity` are at most eight and `logical_tools`
is the enabled count selected by the four- or eight-dock calibration workflow.
Marlin's internal `NoTool` sentinel is never reported as a ninth tool.
An OctoPrint plugin can use these read-only values to populate its printer
profile without hard-coded model tables. Values are snapshots: query again
after changing firmware motion limits.

For INDX automatic pressure-advance calibration, every manifest association is
validated against enabled tool configuration before any tool-change or XY
motion. Duplicate physical/logical entries and stale or disabled mappings are
rejected. M976 keeps the selected tool through measurement, enters the cleaner
only through its native keep-out-aware `G750` approach, extrudes at the prime
block, wipes/breaks the strand, ejects the pellet, and exits through
the native cleaner route. Hosts must not add purge-bucket moves or tool
park/pick commands around M976.
INDX M976 never probes or cleans on the bed: the legacy far-right loadcell
cleanup rectangle overlaps the tool-8 dock and is a forbidden keep-out. Batch
physical indices are passed directly to the physical toolchanger rather than
being reinterpreted as mapped G-code tools. A fresh strand is wiped/broken
before pellet ejection.

After INDX XY homing, ordinary serial `G0`/`G1` XY destinations and the complete
envelope of serial `G2`/`G3` arcs may not cross the front dock boundary or enter
the right-side cleaner/purge-bucket strip. Z-only and E-only commands remain
valid while a native operation is temporarily inside a service area. Other
machine bounds retain their normal software-endstop behavior. Only native
tool-change and cleaner commands may enter service areas; they use calibrated
segmented keep-out paths.

## Lifetime and job statistics

```text
@RME STATS QUERY
```

The read-only response is split into `RME_STATS`, `RME_STATS_OPERATIONS`,
`RME_STATS_FAILURES`, and `RME_STATS_MEMORY` records. Distances and extruded filament are reported in
meters; lifetime, current-job, and filter-use times are seconds. Operations
include successful MMU changes and tool picks. Machines with waste-bin tracking
also report the current pellet count.

Failure fields are intentionally separate rather than combined into a
misleading total. Crash, power-panic, and `*_total` MMU counters are persistent.
MMU `*_since_reset` counters follow the printer's existing statistics-reset
semantics. Unsupported optional hardware fields are omitted, except
`filtering_time_s`, which is zero
on machines without filtration. `jobs_started` is the persistent job sequence
counter and is not a successful-print count.
`RME_STATS_MEMORY` reports the instantaneous `heap_free` and fixed
`heap_total` byte counts. It is diagnostic telemetry: hosts may sample it at
connection and around a failed operation, but must not poll it continuously or
infer print state from it.

## USB filesystem and firmware operations

The filesystem service is confined to the user-visible `/usb` volume. Paths
are relative to that root and percent-encode spaces and reserved characters.
Absolute paths, `..`, duplicate separators, internal flash, configuration, and
system partitions are rejected. Discover support with:

```text
@RME FILE CAPS
@RME FILE LIST path=/
@RME FILE STAT path=jobs/part.bgcode
@RME FILE READ path=jobs/part.bgcode offset=0 length=48
@RME FILE READ_BINARY path=jobs/part.bgcode offset=0 length=512
```

`LIST` emits `RME_FILE_ENTRY` records followed by `RME_FILE_LIST_END`. `READ`
returns at most 48 bytes per request as Base64 in `RME_FILE_DATA`; continue from
`offset + length` until `eof=1`.

RME upload internals are deliberately absent from both RME `LIST` and Prusa
Connect directory reports. This includes the protected `FWUPD.RME` candidate,
its `FWUPD.UI` handoff marker, and every `.rme-part`, `.rme-meta`, or `.rme-old`
sidecar. Hiding them affects discovery only: an idle RME host may explicitly
`STAT`, `READ`, or `DELETE` a known partial, metadata, or rollback path for
diagnosis and cleanup. Use `FIRMWARE UNSTAGE`, not generic `DELETE`, to remove
the verified protected candidate and its associated private files atomically.

For fast downloads, `CAPS` advertises
`binary_read=1 binary_read_chunk=512`. After `READ_BINARY`, consume the
`RME_FILE_BINARY_READ_READY` line, then switch the receive parser for exactly
one raw frame. Its ten-byte little-endian header contains `offset:u32`,
`length:u16`, and `crc32:u32`, followed immediately by `length` payload bytes.
Verify the offset and CRC, switch back to line parsing, and consume
`RME_FILE_BINARY_READ_COMPLETE next=<offset> eof=<0|1>` plus the normal `ok`.
Request the returned `next` offset until `eof=1`. Each request is deliberately
bounded to 512 bytes, so control traffic is never blocked by an entire large
download and a failed chunk can be retried independently. Legacy Base64 reads
remain supported unchanged.

The header shows the indigo R and transfer percentage while RME owns an upload
or multi-chunk download. It uses the transfer-status position rather than
adding another competing service indicator; the ordinary session R returns
when the transfer finishes.

Binary-safe, restartable uploads require the final byte count and SHA-256:

```text
@RME FILE WRITE_BEGIN path=jobs/part.bgcode size=12345 sha256=<64 hex digits>
@RME FILE WRITE_CHUNK path=jobs/part.bgcode offset=0 data=<Base64, up to 48 decoded bytes>
@RME FILE WRITE_END path=jobs/part.bgcode
@RME FILE ABORT
```

Negotiated bulk upload removes the per-48-byte round trip while retaining the
commands above as a fallback:

```text
@RME FILE WRITE_BULK_BEGIN path=jobs/part.bgcode size=12345 sha256=<64 hex digits>
@RME FILE WRITE_BULK_CHUNK offset=0 data=<Base64, up to 384 decoded bytes>
@RME FILE WRITE_BULK_CHUNK offset=384 data=<Base64, up to 384 decoded bytes>
@RME FILE WRITE_BULK_END
```

`CAPS` advertises `bulk=1 bulk_chunk=384 bulk_window=4 overwrite=1`. A host
may pipeline four sequential chunks and then waits for the cumulative
`RME_FILE_BULK_ACK` offset before sending the next window. Firmware drains the
bounded CDC FIFO continuously. Its RX backlog is sized for the three complete
encoded commands that may follow the command currently being committed, while
the cumulative ACK prevents a fifth command from entering the window. Storage
latency therefore cannot truncate an in-flight command or disconnect the endpoint.
The stateful serial line reader cannot be entered recursively while filesystem
code is committing a chunk. Consequently, a nested scheduler pass cannot
overwrite an in-flight command or expose its Base64 payload as ordinary
G-code. Hosts may use the
advertised window without serializing every chunk on an individual `ok`.
If a plugin ever sees Base64 payload reported as an unknown G-code, it must
treat that as a firmware/transport integrity failure, stop the window, and use
the documented ABORT or matching-BEGIN resume workflow; payload text is never
a valid command. The general `upload_timeout_ms` watchdog also suspends an
abandoned text/bulk upload, releases the shared latch, and retains its durable
committed prefix for a matching BEGIN to resume.
Offset, declared-size, atomic temporary-file, SHA-256, abort, and final-rename
guarantees are identical to legacy upload. Binary upload remains preferred for
maximum throughput.
Signed BBF files use the same bulk upload followed by `@RME FILE FLASH`.

For maximum throughput, `CAPS` also advertises
`binary=1 binary_chunk=512 binary_window=3`. Start with:

```text
@RME FILE WRITE_BINARY_BEGIN path=firmware/update.bbf size=<bytes> sha256=<64 hex digits>
```

After `RME_FILE_BINARY_READY`, send raw little-endian frames containing
`offset:u32`, `length:u16`, `crc32:u32`, then `length` payload bytes. Payloads
are at most 512 bytes and three sequential frames may be in flight. The entire
advertised window (three 522-byte frames) fits in the 2048-byte CDC receive
FIFO; a host may therefore pipeline it without pacing or dropped prefixes.
Firmware emits cumulative `RME_FILE_BINARY_ACK` offsets. A zero-length frame at the
final offset flushes, verifies SHA-256, atomically renames, and returns to line
mode. A zero-length frame with offset `0xffffffff` suspends the partial file.
Recoverable frame failures return `RME_FILE_BINARY_NACK` with the last
committed offset and `reason=offset_mismatch`, `size_exceeded`, `crc_mismatch`,
`chunk_too_large`, or `completion_offset_mismatch`. Legacy text protocols
remain unchanged.

The upload control block is guarded independently of the payload buffer. If a
guard fails, firmware does not call filesystem or hash functions through the
damaged state: it restores line mode, releases transfer ownership, preserves
the durable partial/metadata for reboot recovery, and reports
`echo:RME_ERROR workflow=file code=state_corrupt`.

The ten-byte header and payload are raw bytes: do not add CR/LF, Marlin line
numbers/checksums, or Base64. Raw mode owns the receiver until a completion or
abort frame returns it to line mode, so unframed ASCII G-code and service
commands cannot be interleaved during that interval. The printer's independent motion,
heater, and safety tasks continue to execute. Hosts cancel with the binary
`0xffffffff` abort frame and must wait for the abort/completion response before
resuming line traffic. On NACK, discard unacknowledged frames and restart at
the returned committed offset. For compatibility with a host whose raw writer
has failed, the exact line `@RME FILE ABORT` is also recognized after it forms
a malformed binary header. Both abort forms return
`RME_FILE_BINARY_ABORTED offset=<n> resumable=1` and restore line mode; the
ordinary line-mode `ABORT` command still discards the partial upload.

The receiver never trusts a malformed header's declared length. It slides a
bounded ten-byte header window until it finds a plausible committed-offset,
control, or abort frame. A corrupt window produces one diagnostic NACK while
recovery is active; stale frames from the old host window do not produce a
NACK storm. This guarantees that a corrupt length (including 65535) cannot
consume a later abort/control frame indefinitely. If raw input is inactive for
the advertised `binary_timeout_ms`, firmware closes the stream, releases the
shared transfer slot, retains the durable partial and metadata, restores line
mode, and reports:

```text
RME_FILE_BINARY_SUSPENDED offset=<committed> resumable=1 reason=inactivity_timeout
```

A storage-write or SHA-state failure closes the stream, restores line mode,
retains the committed partial, and reports `echo:RME_ERROR workflow=file
code=<reason> offset=<n> resumable=1`. Text transports distinguish
`decode_failed` and `chunk_too_large`; all modes distinguish `size_exceeded`,
`disk_write_failed`, and `hash_failed`. Send a matching BEGIN with the same
path, size, and SHA-256 to resume. Firmware reopens and re-hashes the partial,
then replies with `*_READY offset=<n> resumed=1`. The resumed transport may
differ from the failed one, so binary can fall back to bulk or legacy text
without retransmitting the verified prefix.
If reopening or re-hashing a matching durable partial fails, firmware reports
`echo:RME_ERROR workflow=file code=resume_failed offset=<committed>
resumable=1`, restores line mode, releases the shared transfer latch, and
preserves the partial and metadata. A host must retry the identical BEGIN or
explicitly ABORT; it must not infer an offset-zero restart from this error.
Selecting a different BEGIN only changes the checkpoint currently held in RAM;
it does not delete sidecars belonging to another durable host manifest.
Metadata is written and synced through a private `.rme-tmp` file before atomic
publication. Startup/resume accepts a complete temporary record if power was
lost during publication; hosts and Connect must treat it as private metadata.

Binary mode also reserves `offset=0xfffffffe` for an out-of-band control frame.
Its nonzero payload is one complete ASCII `@RME` command without CR/LF, and its
length and CRC use the normal header fields. Firmware dispatches the command,
does not write or hash those bytes, and terminates the response with
`RME_FILE_BINARY_CONTROL_COMPLETE` and `ok`. Transfer-mutating FILE commands
are rejected in this channel; use `offset=0xffffffff,length=0` or the framed
`@RME FILE ABORT` control for suspension. Ordinary upload offsets and the
legacy binary format are unchanged.

`CAPS` advertises `binary_control=1 binary_control_offset=4294967294
resumable_abort=1 durable_resume=1 shared_transfer_latch=1`. A compact
`.rme-meta` sidecar stores the
declared size, SHA-256, and final path beside `.rme-part`; the committed offset
is recovered from the partial file and its prefix is re-hashed. USB disconnect
automatically suspends raw mode, so reconnect or firmware restart can issue the
same BEGIN and resume safely. Completion or explicit line-mode ABORT removes
the private sidecar.

### Plugin recovery and orphan cleanup workflow

Because private artifacts are intentionally omitted from directory listings,
Connect filters the FAT long filename it publishes, not only the unrelated
8.3 alias returned in `dirent::d_name`. A host must keep a small durable upload
manifest of its own. Record the final
relative path, declared size, SHA-256, and selected transport before sending
BEGIN, and remove that record only after `RME_FILE_WRITE_COMPLETE` or
`RME_FILE_BINARY_COMPLETE`. On startup or reconnect, process each unfinished
manifest entry as follows:

1. Query `FILE CAPS` and wait through `transfer_busy` or `printer_busy` without
   sending payload bytes.
2. Send the same `WRITE_BEGIN`, `WRITE_BULK_BEGIN`, or `WRITE_BINARY_BEGIN`
   using the manifest's exact final path, size, and SHA-256. Firmware validates
   the matching `<path>.rme-meta`, re-hashes `<path>.rme-part`, and returns a
   READY record with `offset=<committed>` and `resumed=1`.
3. To resume, continue from exactly that offset. The transport may be changed
   after reconnect; its BEGIN still uses the same path, size, and SHA-256.
4. To discard instead, deliberately recover with `WRITE_BEGIN` or
   `WRITE_BULK_BEGIN` (not binary BEGIN), then send line-mode `@RME FILE ABORT`
   immediately after READY. This is the preferred cleanup because firmware
   removes the matching partial and metadata together while holding the shared
   transfer latch. A raw binary abort only suspends and remains resumable.

Do not scan Connect or `FILE LIST` for orphan names, and do not parse
`.rme-meta` as a public file format. If the plugin has lost its manifest and
the user supplies the original destination, it may probe the mechanically
derived `<path>.rme-part` and `<path>.rme-meta` names with `FILE STAT`, then
delete those exact paths with `FILE DELETE` while idle. Treat `not_found` as
already clean. Delete neither an active transfer nor an `.rme-old` rollback
file speculatively; the latter is firmware-owned recovery state. For firmware
uploads mapped to `FWUPD.RME`, use `FIRMWARE QUERY` and `FIRMWARE UNSTAGE`
instead of reconstructing or deleting private paths individually.

RME, Connect, Link, and slicer uploads share one storage-transfer latch. Every
RME BEGIN acquires it before opening or recovering a partial file and retains
it through verification and atomic publication. If another transfer owns the
latch, the command returns `echo:RME_ERROR workflow=file code=transfer_busy`
without entering raw mode or changing upload state. Hosts should wait for the
current transfer to finish; they must not retry chunks or arm binary parsing.
The same response defers READ/READ_BINARY, DELETE, RENAME, MKDIR, PRINT,
FLASH, and crash-dump export while storage is owned. `printer_busy` separately
means a write or mutation was attempted while the printer was not idle.

Connect downloads pause network traffic when printing begins while retaining
their slot, partial file, progress, and retry budget. They resume after the
print. Consequently a paused Connect transfer intentionally continues to
return `transfer_busy` to RME and Link until it completes or is stopped.

## Authoritative firmware staging

Firmware stage state is separate from directory listing and ordinary BBF
files. Query the application-owned state with:

```text
@RME FIRMWARE QUERY
RME_FIRMWARE candidate=0 armed=0 state=idle
ok
```

A verified upload to the legacy wire name `FWUPD.BBF` is stored under the
protected, non-bootloader-discoverable `/usb/FWUPD.RME` name. Only that
protected candidate is reported:

```text
RME_FIRMWARE candidate=1 armed=0 state=ready path=FWUPD.RME size=<bytes> sha256=<64-lowercase-hex>
```

Successful upload finalization atomically stores the verified size and digest
in a private sidecar. `FIRMWARE QUERY` normally returns that cached metadata
immediately and does not re-hash the BBF. A candidate created by older firmware
starts cooperative background validation and immediately returns
`RME_FIRMWARE candidate=1 state=validating size=<bytes> progress=<bytes>`.
The serial scheduler reads only a small bounded slice per pass, so ordinary
G-code and other RME commands continue to run. It emits structured progress and
`echo:busy: processing` at least once per second, then asynchronously emits the
final `state=ready` record with SHA-256. A media read failure returns
`workflow=firmware code=query_read_failed`, and a scan exceeding 15 seconds
returns `workflow=firmware code=query_timeout`; neither condition may leave the
serial interface or transfer latch occupied. After successful recovery the
metadata is cached, so later queries are constant-time. The private
`.rme-verified` and `.rme-verified-tmp` files are hidden from Connect and file
listings and are removed by `FIRMWARE UNSTAGE`.

`candidate=1` is never inferred from another `.BBF` file. Immediately before
the explicit `FLASH`/`M997` handoff resets the machine, both the cleanup marker
and exact retained bootloader filename have been set and firmware emits:

```text
RME_FIRMWARE candidate=1 armed=1 state=restarting path=FWUPD.RME
RME_FIRMWARE_RESTART reconnect=1
```

`armed=1` requires both the retained one-shot selection for `FWUPD.RME` and its
cleanup marker; directory contents alone cannot arm it. The application arms
the retained exact-file request first and then atomically publishes the marker.
While that request still selects `FWUPD.RME`, the application must preserve the
candidate even if its normal server task observes the marker before reset. The
next application startup treats the previous retained request as consumed;
only a request armed during the current application boot can inhibit cleanup.
Marker-driven cleanup retries transient filesystem failures at most once per
second, under the shared transfer latch, until the candidate, private verified
metadata and marker are gone. A conclusive absent marker stops checks for that
media lifetime; merely uploaded candidates are never removed. A private `FWUPD.UI.tmp` used for atomic
marker publication is hidden from listings and removed by `FIRMWARE UNSTAGE`.

An idle host can discard a candidate idempotently:

```text
@RME FIRMWARE UNSTAGE
RME_FIRMWARE_UNSTAGED candidate=0 armed=0
ok
```

UNSTAGE rejects an armed request, a print, or an active RME/Connect/Link
transfer. It briefly owns the shared transfer latch and removes only
`FWUPD.RME`, its private RME partial/metadata/rollback siblings, and its private
cleanup marker. It never scans for or deletes ordinary BBFs. Generic DELETE or
RENAME cannot mutate the protected candidate; use UNSTAGE instead. QUERY may
return `workflow=firmware code=transfer_busy` while storage is owned so hashing
the candidate cannot race an upload.

Chunks must be contiguous. Firmware writes a `.rme-part` sibling, verifies the
size and SHA-256, flushes it to media, and atomically renames it only after a
successful `WRITE_END`. If the destination is an existing regular file,
firmware keeps it as a rollback sibling until the verified replacement is in
place; all legacy, bulk, and binary upload modes therefore support overwrite.
Directories are never overwritten. `ABORT` removes the partial file. Mutating operations
are refused while printing:

```text
@RME FILE MKDIR path=jobs
@RME FILE RENAME path=jobs/old.bgcode dest=jobs/new.bgcode
@RME FILE DELETE path=jobs/new.bgcode
@RME FILE PRINT path=jobs/part.bgcode
@RME FILE FLASH path=firmware/6.6.3-RME.bbf
@RME FILE CRASH_DUMP path=dump_buddy.bin
```

When `crash_dump=1` is advertised, `CRASH_DUMP` exports the retained Buddy
crash dump to the requested `/usb` path. It first reports
`RME_FILE_CRASH_DUMP_BEGIN path=<path> size=<bytes>`, periodically emits
`echo:busy: processing` and
`RME_FILE_CRASH_DUMP_PROGRESS written=<bytes> size=<bytes>`, and finishes with
`RME_FILE_CRASH_DUMP_SAVED`. Hosts must extend their command timeout on either
progress response. `no_crash_dump` means there is no valid retained
dump, `printer_busy` defers export until filesystem activity is safe, and
`crash_dump_write_failed` identifies media/export failure.

`PRINT` and `FLASH` are validated, copied into the normal firmware command
queue, and acknowledged as queued; they therefore use the same print-state and
bootloader-validation paths as local UI operations. `FLASH` accepts only BBF
files. The filesystem protocol never exposes raw internal storage.

## Prompts and recovery workflows

The plugin can render and answer the printer's current prompt without guessing
which screen is visible:

```text
@RME DIALOG QUERY
@RME DIALOG RESPOND A"Retry"
@RME DIALOG RESPOND S0
```

`QUERY` first reports a machine-readable dialog route, followed by the actions
offered by the active firmware prompt:

```text
RME_DIALOG workflow=indx_tool_change phase=pickup_failed state=waiting
RME_PROMPT Retry,Abort
ok
```

A response
is accepted only when it belongs to that prompt. MMU failures use this same
guarded dialog workflow:

```text
@RME DIALOG QUERY
@RME DIALOG RESPOND A"Retry"
@RME DIALOG RESPOND A"Unload"
@RME DIALOG RESPOND A"MMU_disable"
```

The unknown-tool INDX dock picker transfers a slot value rather than a normal
button response. Select it with the guarded operation below (zero-based slot,
so `slot=3` is the UI's Dock 4):

```text
@RME DIALOG QUERY
RME_DIALOG workflow=indx_tool_detection phase=unknown_tool_detected state=waiting
RME_PROMPT Continue
ok
@RME DIALOG RESPOND A"Continue"
ok
@RME DIALOG QUERY
RME_DIALOG workflow=indx_slot_selection phase=select_slot state=active
RME_PROMPT none
ok
@RME INDX SLOT SELECT slot=3
ok
```

The selection is accepted only while that exact firmware phase is active and
only for a slot the local screen would offer. Errors report
`workflow=indx_slot_selection` with `invalid_slot`, `disabled_slot`, or
`no_active_selection`; non-INDX machines report the structured `unsupported`
response. This prevents delayed plugin input from parking an unrelated tool.

Stuck-filament recovery and tool mapping provide dedicated operations:

```text
@RME STUCK QUERY
@RME STUCK CONTINUE
@RME STUCK UNLOAD
@RME STUCK ABORT
@RME TOOLMAP QUERY
@RME TOOLMAP SET logical=1 physical=3
@RME TOOLMAP ENABLE value=1
@RME TOOLMAP RESET
```

Spool joins can be inspected and configured without using the human-readable
`M864` interface:

```text
@RME SPOOLJOIN QUERY
RME_SPOOLJOIN count=2
RME_SPOOLJOIN_ENTRY index=0 from=0 to=2
RME_SPOOLJOIN_ENTRY index=1 from=2 to=4
ok

@RME SPOOLJOIN ADD from=0 to=2 tx=126
RME_CHANGE domain=spooljoin key=joins origin=host tx=126
ok

@RME SPOOLJOIN RESET tx=127
RME_CHANGE domain=spooljoin key=joins origin=host tx=127
ok
```

`SET` is accepted as an alias for `ADD`. Adding to the source of an existing
chain appends to that chain, matching the printer UI and `M864 J` behavior.
Self-joins, disabled or out-of-range tools, duplicate destinations, and loops
return `workflow=spool_join code=invalid_join`. Spool joins are print-session
configuration: they are not written as a persistent user setting, although
power-panic recovery preserves them with the interrupted job. `RESET` removes
all joins. Machines without spool-join support return
`workflow=spool_join code=unsupported feature=spool_join`; hosts should hide
the controls after that response.

Long-running calibration commands issued over serial keep the configured
`active` lighting state for the complete operation, even when no print or GUI
wizard is active. This includes `G427` tool-offset calibration, `M976`
pressure-advance calibration, `M972` phase-stepping calibration, and the INDX
dock, nozzle-cleaner, and tool-offset wizard commands (`M1982`, `M1983`, and
`M1985`). The hold is scoped to command execution and starts
the normal activity timeout when the command returns; it does not alter saved
brightness or timeout settings.

Tool-offset calibration also publishes live workflow events for both the local
wizard and serial `G427` runs. Hosts should route
`workflow=indx_tool_offset_calibration`; phase names are `intro`, nozzle-cleaning
or nozzle-confirmation phases, `moving_away`, `homing`, `picking_tool`,
`calibrating`, and the terminal `success` or `failed`. `G427` includes bounded
per-tool progress and a final 100-percent success event.

INDX dock calibration has independent, persistent X and Y acceptance
tolerances. The defaults are `tolerance_x=2.5` mm and `tolerance_y=1.0` mm;
each value may be set from 0.5 through 5.0 mm in 0.1 mm increments. These are
validation tolerances around the machine-defined dock positions, not changes
to the dock positions themselves. The same saved values are shown by the dock
settings and calibration-failure screens.

After measuring a dock, firmware must successfully pick and park that tool
three consecutive times before marking the dock calibrated and advancing to
the next selected dock. A failed validation cycle invalidates that dock and
enters the normal dock retry/abort screen; hosts should keep presenting the
`dock_calibration` workflow until it succeeds or is aborted.

```text
@RME DOCK QUERY
RME_DOCK tolerance_x=2.50 tolerance_y=1.00
ok

@RME DOCK SET tolerance_x=2.5 tolerance_y=1.0 tx=125
RME_DOCK tolerance_x=2.50 tolerance_y=1.00
RME_CHANGE domain=dock key=tolerance origin=host tx=125
ok
```

`SET` accepts either axis by itself. It is idle-only and rejects missing,
malformed, or out-of-range values with `workflow=dock`. Non-INDX machines
return `code=unsupported feature=indx`; hosts should hide this setting after
that response.

Before XY is homed, serial `G0`/`G1` jogging uses conservative assumed
coordinates so a host cannot unknowingly drive into tool hardware. INDX starts
unknown Y at 0 and unknown X at its maximum (protecting the front docks and
right-side purge bucket); XL starts unknown Y at its maximum because its docks
are at the rear. Requested motion is clamped to the remaining safe interval.
Internal homing and calibration motion is not rewritten by this host guard.

Workflow identifiers are stable handler-routing keys. Current firmware emits
`mmu`, `filament_load`, `filament_unload`, `tool_change`, `filament_runout`,
`filament_movement`, `extrusion_flow_limit`, `stuck_filament`,
`pressure_advance`, `probing`, `heating`, `firmware_update`,
`waste_bin`, `chamber_vent`, `filtration`, and the generic `printer` fallback.
INDX adds `indx_tool_detection`, `indx_slot_selection`, `indx_tool_change`,
`indx_dock_calibration`, `indx_tool_offset_calibration`,
`indx_nozzle_cleaner_calibration`, and the generic `indx` fallback. The
associated `phase` distinguishes detected/unknown or lost tools, dock
selection and parking, pickup/park failures, each calibration stage, and its
success or failure. Hosts should use `workflow` for routing and `phase` for
the specific screen or error text; `state=waiting` means the firmware expects
an action. Unknown future INDX phases deliberately use `workflow=indx
phase=unknown` instead of being mislabeled as an unrelated failure.
MMU progress events expose stable snake-case states for idler, selector,
FINDA, extruder, nozzle, cut, eject, homing, ramming, and hardware-test phases;
repeated reports are limited to state changes or five-percent progress changes.
Filtration uses `code=mid_print` or `code=post_print` and reports commanded fan
PWM as a percentage. The event announces the workflow; the active
firmware FSM remains authoritative for its actions. After an error or a
`state=waiting` event, issue `@RME DIALOG QUERY`, render the returned actions,
and answer with `@RME DIALOG RESPOND A"<action>"`. This provides specialized
host presentation without duplicating firmware recovery policy.

Unsupported features and unknown frames return a nonfatal
`echo:RME_ERROR code=...` record followed by `ok`. They never use Marlin's
`Error:` prefix, so OctoPrint can report the plugin error without cancelling an
active print.

## Host integration rules

- Treat `@RME` as a control protocol, never as slicer start/end G-code.
- Serialize it through the existing host connection so line numbers and
  checksums stay coherent.
- Enable remote UI only while an authenticated plugin session needs it.
- Open one event session per serial connection and close it before disconnect.
- On a structured error/waiting event, query the dialog instead of assuming
  that every error with the same workflow offers identical actions.
- Prefer named recovery actions (`M876 A"..."`) for firmware dialogs; general
  navigation is useful for screens without a dedicated service action.
- Poll queries at a modest rate. The receiver remains available during blocking
  G-code, but it is not a telemetry streaming channel.
- Use normal emergency and recovery commands for safety actions. The remote UI
  channel does not bypass firmware safety checks or screen ownership.

### Tune delta queries

`RME_MACHINE tune_delta=1` advertises sequenced tune deltas. Plain
`@RME TUNE QUERY` remains a full snapshot, including tool mapping. Replies add
`delta=0 seq=<uint32>` without removing existing fields. Older hosts may ignore
the extra metadata and continue using full queries.

After receiving a full snapshot, a capable host may request
`@RME TUNE QUERY since=<last-seq>`. A matching baseline produces
`RME_TUNE delta=1 seq=<next-seq>` with only changed fields. An unchanged result
still sends the metadata heartbeat and normal acknowledgement. Tool mapping is
sent only when changed, or on a full snapshot. Sensor loss explicitly changes
its value to `unknown`/`-1`, never silently retains the previous head reading.
Temperature comparisons use the two-decimal wire precision; RPM is not rounded
or reconstructed from PWM.

A missing baseline, stale sequence, session OPEN, or plain query forces a full
snapshot. Hosts must merge partial replies only with a contiguous valid
baseline, reset on reconnect, and request full state after a gap. The companion
plugin also obtains full state at least every 30 seconds. Sequence numbers wrap
at uint32. The firmware cache is bounded and allocation-free; the protocol does
not change print control, sensor acquisition, runout handling, or safety policy.
