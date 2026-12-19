#include <serial_printing.hpp>
#include <rme_preflight.hpp>
#include <state/printer_state.hpp>
#include <option/developer_mode.h>
#include <config_store/store_instance.hpp>
#include <option/has_loadcell.h>
#if HAS_LOADCELL()
    #include <feature/extrusion_calibration.hpp>
#endif
#include <printer_lock.hpp>
#include <serial_remote_control.hpp>
#include "../Marlin/src/core/serial.h"
#include "../Marlin/src/gcode/lcd/M73_PE.h"
#include <rme_host_progress.hpp>
#include <rme_tool_change_progress.hpp>
#include <interrupt_disabler.hpp>
#include <rme_passive_command.hpp>
#include <option/has_crash_detection.h>
#if HAS_CRASH_DETECTION()
    #include <serial_collision_recovery.hpp>
    #include <serial_collision_journal.hpp>
    #include <module/motion.h>
    #include <gcode/gcode.h>
    #include <feature/prusa/crash_recovery.hpp>
    #include <feature/phase_stepping/phase_stepping.hpp>
#endif

static rme_host_progress::State rme_progress;
static rme_tool_change_progress::State tool_change_progress;
#include <option/has_side_leds.h>
#if HAS_SIDE_LEDS()
    #include <leds/side_strip_handler.hpp>
    #include <rme_light_mode.hpp>
#endif
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <option/has_wastebin_fill_tracking.h>
#if HAS_WASTEBIN_FILL_TRACKING()
    #include <feature/wastebin_watcher/wastebin_watcher.hpp>
#endif

uint32_t SerialPrinting::last_serial_indicator_ms = 0;
uint8_t SerialPrinting::last_host_progress_percent = 0;
uint32_t SerialPrinting::last_host_progress_ms = 0;
uint32_t SerialPrinting::last_host_time_to_end_s = 0;
uint32_t SerialPrinting::last_host_time_to_end_ms = 0;
uint32_t SerialPrinting::status_message_baseline_id = 0;
const char *SerialPrinting::last_status_message = nullptr;
int8_t SerialPrinting::last_status_progress = -1;

#if HAS_CRASH_DETECTION()
namespace buddy::serial_collision {
namespace {
    Journal<MAX_CMD_SIZE> journal;
    static_assert(sizeof(journal) <= 1024, "Serial collision journal must preserve heap headroom");
    uint32_t current_token = Journal<MAX_CMD_SIZE>::invalid;
    bool recovering = false;
    std::optional<PhysicalToolIndex> recovery_tool;
    std::optional<VirtualToolIndex> recovery_filament;

    bool interrupted() {
        return crash_s.get_state() != Crash_s::PRINTING && crash_s.get_state() != Crash_s::IDLE;
    }

    const char *command_payload(const char *command) {
        while (*command == ' ') {
            ++command;
        }
        if (*command == 'N') {
            ++command;
            if (*command == '-') {
                ++command;
            }
            while (*command >= '0' && *command <= '9') {
                ++command;
            }
            while (*command == ' ') {
                ++command;
            }
        }
        return command;
    }

    bool passive_command(const char *command) {
        // Display/progress/telemetry traffic must not force a printing stop or be
        // replayed as motion. Unknown commands remain conservative drain barriers.
        command = command_payload(command);
        if (std::strncmp(command, "M976", 4) == 0
            && (command[4] == ' ' || command[4] == '\t')
            && rme_passive_command::keeps_idle(command)) {
            return true;
        }
        for (const char *code : { "M73", "M105", "M114", "M115", "M117" }) {
            const size_t length = std::strlen(code);
            if (std::strncmp(command, code, length) == 0
                && !(command[length] >= '0' && command[length] <= '9') && command[length] != '.') {
                return true;
            }
        }
        return false;
    }

    bool motion_command(const char *command) {
        // Numbered/checksummed commands retain their original text for replay.
        command = command_payload(command);
        if (*command++ != 'G') {
            return false;
        }
        while (*command == '0' && command[1] >= '0' && command[1] <= '9') {
            ++command;
        }
        return *command >= '0' && *command <= '3'
            && !(command[1] >= '0' && command[1] <= '9') && command[1] != '.';
    }
} // namespace

void reset() {
    journal.clear();
    current_token = Journal<MAX_CMD_SIZE>::invalid;
    recovering = false;
    recovery_tool.reset();
    recovery_filament.reset();
}

bool pending() { return recovering; }
bool monitoring_available() { return crash_s.is_enabled() && !phase_stepping::any_axis_enabled(); }
bool tool_unchanged() {
    return recovery_tool == PhysicalToolIndex::currently_selected_opt()
        && recovery_filament == VirtualToolIndex::currently_selected_opt();
}
void suspend() {
    crash_s.deactivate();
    current_token = Journal<MAX_CMD_SIZE>::invalid;
}

bool prepare(const char *command) {
    if (!marlin_server::serial_print_active() || marlin_vars().print_state != marlin_server::State::Printing) {
        return true;
    }
    if (interrupted() || recovering) {
        return false;
    }
    if (!monitoring_available()) {
        // Respect the user's motion/detection settings. Do not add barriers
        // or pretend to monitor stalls in an incompatible phase-stepping mode.
        if (crash_s.is_active()) {
            planner.synchronize();
            if (interrupted()) {
                return false;
            }
            suspend();
            journal.clear();
        }
        return true;
    }
    const bool motion = motion_command(command);
    if (!motion && passive_command(command)) {
        return true;
    }
    if (!motion) {
        planner.synchronize();
        // An ISR may have interrupted the drain. Do not consume this command
        // or discard any checkpoint until recovery has handled that snapshot.
        if (interrupted() || marlin_vars().print_state != marlin_server::State::Printing) {
            return false;
        }
        journal.clear();
        current_token = Journal<MAX_CMD_SIZE>::invalid;
        crash_s.deactivate();
    }
    if (!motion) {
        return true;
    }
    do {
        journal.retire_completed([](uint32_t token) { return crash_s.serial_checkpoint_in_flight(token); });
        if (!journal.full()) {
            break;
        }
        // Maintain lookahead rather than stopping every eight short moves.
        // Wait only for the oldest protected command to finish physically.
        idle(true);
        if (interrupted() || marlin_vars().print_state != marlin_server::State::Printing) {
            return false;
        }
    } while (true);
    const auto *record = journal.append(command, feedrate_mm_s, gcode.axis_relative);
    if (!record) {
        return false;
    }
    current_token = record->token;
    if (crash_s.get_state() == Crash_s::IDLE) {
        crash_s.set_state(Crash_s::PRINTING);
    } else {
        crash_s.activate();
    }
    return true;
}

uint32_t gcode_position(uint32_t media_position) {
    return marlin_server::serial_print_active() && current_token != Journal<MAX_CMD_SIZE>::invalid
        ? current_token
        : media_position;
}

bool begin() {
    // Native replay can only recover segmented XYZ moves with known Z. A
    // toolchange/no-tool/unknown-position snapshot must never be guessed.
    recovering = true;
    recovery_tool = PhysicalToolIndex::currently_selected_opt();
    recovery_filament = VirtualToolIndex::currently_selected_opt();
    return crash_s.has_motion_snapshot && !crash_s.is_toolchange_event()
        && (crash_s.recover_flags & Crash_s::RECOVER_PARTIAL_REPLAY)
        && crash_s.crash_axes_home_level.is_homed(Z_AXIS, AxisHomeLevel::imprecise)
        && recovery_tool.has_value()
        && recovery_filament.has_value()
        && journal.freeze(crash_s.sdpos);
}

bool replay_one() {
    if (!recovering || marlin_vars().print_state != marlin_server::State::Printing) {
        return false;
    }
    const auto *record = journal.next();
    if (!record) {
        return false;
    }
    current_token = record->token;
    feedrate_mm_s = record->feedrate;
    gcode.axis_relative = record->relative;
    // Replay is internal: the host already received the original command's
    // acknowledgement. Never emit another numbered-command acknowledgement.
    gcode.process_subcommands_now(const_cast<char *>(record->command.data()));
    if (!interrupted()) {
        journal.advance();
        if (!journal.replaying()) {
            recovering = false;
        }
    }
    return true;
}
} // namespace buddy::serial_collision
#endif

namespace {
const char *classify_workflow(const char *message) {
    if (strstr(message, "MMU")) {
        return "mmu";
    }
    if (strstr(message, "loading filament") || strstr(message, "Loading filament")) {
        return "filament_load";
    }
    if (strstr(message, "unloading filament") || strstr(message, "Unloading filament")) {
        return "filament_unload";
    }
    if (strstr(message, "vent") || strstr(message, "Vent")) {
        return "chamber_vent";
    }
    if (strstr(message, "filter") || strstr(message, "Filter")) {
        return "filtration";
    }
    if (strstr(message, "Tool change") || strstr(message, "tool change")) {
        return "tool_change";
    }
    if (strstr(message, "Filament runout") || strstr(message, "filament runout")) {
        return "filament_runout";
    }
    if (strstr(message, "stuck") || strstr(message, "Stuck")) {
        return "stuck_filament";
    }
    if (strstr(message, "Pressure") || strstr(message, "PA calibration")) {
        return "pressure_advance";
    }
    if (strstr(message, "Probing") || strstr(message, "probing") || strstr(message, "probe")) {
        return "probing";
    }
    if (strstr(message, "Heating") || strstr(message, "heat soaking")) {
        return "heating";
    }
    if (strstr(message, "firmware") || strstr(message, "Firmware")) {
        return "firmware_update";
    }
    if (strstr(message, "bucket") || strstr(message, "waste")) {
        return "waste_bin";
    }
    return "printer";
}

const char *rme_device_state() {
    switch (printer_state::get_state(false)) {
    case printer_state::DeviceState::Idle:
        return "idle";
    case printer_state::DeviceState::Printing:
        return "printing";
    case printer_state::DeviceState::Paused:
        return "paused";
    case printer_state::DeviceState::Finished:
        return "finished";
    case printer_state::DeviceState::Stopped:
        return "stopped";
    case printer_state::DeviceState::Ready:
        return "ready";
    case printer_state::DeviceState::Busy:
        return "busy";
    case printer_state::DeviceState::Attention:
        return "attention";
    case printer_state::DeviceState::Error:
        return "error";
    case printer_state::DeviceState::Unknown:
        return "unknown";
    }
    return "unknown";
}

void emit_rme_event(const char *type, const char *workflow, const char *state, const char *code, const char *message, int progress) {
    SERIAL_ECHOPGM("RME_EVENT seq=");
    SERIAL_ECHO(serial_remote_control::next_event_sequence());
    SERIAL_ECHOPGM(" type=");
    SERIAL_ECHO(type);
    SERIAL_ECHOPGM(" workflow=");
    SERIAL_ECHO(workflow ? workflow : "printer");
    if (state) {
        SERIAL_ECHOPGM(" state=");
        SERIAL_ECHO(state);
    }
    if (code) {
        SERIAL_ECHOPGM(" code=");
        SERIAL_ECHO(code);
    }
    if (progress >= 0) {
        SERIAL_ECHOPGM(" progress=");
        SERIAL_ECHO(progress);
    }
    if (message) {
        SERIAL_ECHOPGM(" message=\"");
        SERIAL_ECHO(message);
        SERIAL_CHAR('"');
    }
    SERIAL_EOL();
}
} // namespace

void SerialPrinting::set_status_message_baseline(uint32_t id) {
    status_message_baseline_id = id;
}

uint32_t SerialPrinting::status_message_baseline() {
    return status_message_baseline_id;
}

void SerialPrinting::reset_status_notifications() {
    last_status_message = nullptr;
    last_status_progress = -1;
}

void SerialPrinting::notify_status(const char *message, int progress_percent, bool force) {
    if (message == nullptr || message[0] == '\0'
        || (!marlin_server::serial_print_active() && !serial_remote_control::session_active())) {
        return;
    }

    progress_percent = progress_percent < -1 ? -1 : (progress_percent > 100 ? 100 : progress_percent);
    const bool changed = message != last_status_message;
    const int progress_delta = progress_percent - last_status_progress;
    const bool useful_progress = progress_percent >= 0
        && (last_status_progress < 0 || progress_delta >= 5 || progress_delta <= -5);
    if (!force && !changed && !useful_progress) {
        return;
    }

    const auto subscription = progress_percent >= 0
        ? serial_remote_control::EventSubscription::progress
        : serial_remote_control::EventSubscription::notification;
    if (serial_remote_control::subscribed(subscription)) {
        // A live RME session is only a communications lease.  Do not describe
        // every event as active: hosts otherwise keep the printer in their
        // active state forever while sending SESSION KEEPALIVE or queries.
        emit_rme_event(progress_percent >= 0 ? "progress" : "notification", classify_workflow(message), rme_device_state(), nullptr, message, progress_percent);
    }
    if (marlin_server::serial_print_active() && serial_remote_control::legacy_notifications_enabled()) {
        SERIAL_ECHOPGM("//action:notification ");
        SERIAL_ECHO(message);
        if (progress_percent >= 0) {
            SERIAL_ECHOPAIR(" ", progress_percent);
            SERIAL_CHAR('%');
        }
        SERIAL_EOL();
    }
    last_status_message = message;
    last_status_progress = static_cast<int8_t>(progress_percent);
}

void SerialPrinting::notify_error(const char *workflow, const char *code, const char *message) {
    if (serial_remote_control::subscribed(serial_remote_control::EventSubscription::error)) {
        emit_rme_event("error", workflow, "waiting", code, message, -1);
    }
    if (marlin_server::serial_print_active() && serial_remote_control::legacy_notifications_enabled()) {
        SERIAL_ECHOPGM("//action:notification ");
        SERIAL_ECHOLN(message);
    }
}

void SerialPrinting::notify_progress(const char *workflow, const char *state, const char *code, const char *message, const int progress_percent) {
    if (serial_remote_control::subscribed(serial_remote_control::EventSubscription::progress)) {
        emit_rme_event("progress", workflow, state, code, message, std::clamp(progress_percent, 0, 100));
    }
}

void SerialPrinting::notify_workflow(const char *workflow, const char *state, const char *message, const int progress_percent) {
    if (serial_remote_control::subscribed(serial_remote_control::EventSubscription::workflow)) {
        emit_rme_event("workflow", workflow, state, nullptr, message, progress_percent);
    }
}

void SerialPrinting::notify_configuration(const char *domain, const char *key, const bool from_host, const uint32_t transaction) {
    if (!serial_remote_control::subscribed(serial_remote_control::EventSubscription::configuration)) {
        return;
    }
    SERIAL_ECHOPGM("RME_CHANGE seq=");
    SERIAL_ECHO(serial_remote_control::next_event_sequence());
    SERIAL_ECHOPGM(" revision=");
    SERIAL_ECHO(serial_remote_control::next_configuration_revision());
    SERIAL_ECHOPGM(" domain=");
    SERIAL_ECHO(domain);
    SERIAL_ECHOPGM(" key=");
    SERIAL_ECHO(key);
    SERIAL_ECHOPGM(" origin=");
    SERIAL_ECHO(from_host ? "host" : "local");
    if (transaction) {
        SERIAL_ECHOPGM(" tx=");
        SERIAL_ECHO(transaction);
    }
    SERIAL_EOL();
}

void SerialPrinting::host_action(const char *action, const char *reason) {
    SERIAL_ECHOPGM("//action:");
    SERIAL_ECHO(action);
    if (reason != nullptr && reason[0] != '\0') {
        SERIAL_CHAR(' ');
        SERIAL_ECHO(reason);
    }
    SERIAL_EOL();
}

void SerialPrinting::print_loop() {
    if (has_serial_timeouted()) {
        marlin_server::serial_print_finalize();
    }
}

void SerialPrinting::start_inactivity_window() {
    const uint32_t now = ticks_ms();
    last_serial_indicator_ms = now ? now : UINT32_MAX;
}

void SerialPrinting::abort() {
    host_action("cancel");
}

void SerialPrinting::resume(bool notify_host) {
    last_serial_indicator_ms = ticks_ms();
    GCodeQueue::pause_serial_commands = false;
    if (notify_host) {
        host_action("resume");
    }
}

void SerialPrinting::pause(bool notify_host) {
    if (notify_host) {
        host_action("pause");
    }
}

void SerialPrinting::paused(const char *reason) {
    host_action("paused", reason);
}

void SerialPrinting::resumed() {
    host_action("resumed");
}

bool SerialPrinting::has_serial_timeouted() {
    auto curr_time { ticks_ms() };
    if (GCodeQueue::has_commands_queued() || planner.processing()) {
        // refresh timer if there are commands still processing, we want to timeout after command finishes, not after when its queued
        last_serial_indicator_ms = curr_time;
        return false;
    }

    if (last_serial_indicator_ms != 0 && uint32_t(curr_time - last_serial_indicator_ms) <= serial_printing_screen_timeout_ms()) {
        return false;
    } else {
        return true;
    }
}

uint32_t SerialPrinting::serial_printing_screen_timeout_ms() {
    return static_cast<uint32_t>(std::max<uint16_t>(1, config_store().serial_print_timeout_s.get())) * 1000;
}

void SerialPrinting::reset_host_progress() {
    clear_host_tool_changes();
    rme_progress = {};
    last_host_progress_ms = 0;
    last_host_progress_percent = 0;
    last_host_time_to_end_ms = 0;
    last_host_time_to_end_s = 0;
}

void SerialPrinting::set_host_progress_percent(uint8_t percent) {
    last_host_progress_percent = percent;
    last_host_progress_ms = ticks_ms();
}

bool SerialPrinting::host_progress_percent(uint8_t &percent, uint32_t now_ms) {
    if (rme_progress.valid(now_ms)) {
        percent = rme_progress.percent;
        return true;
    }
    if (last_host_progress_ms == 0) {
        return false;
    }

    const uint32_t validity_ms = std::max<uint32_t>(serial_printing_screen_timeout_ms(), 60 * 1000);
    if (ticks_diff(now_ms, last_host_progress_ms + validity_ms) > 0) {
        return false;
    }

    percent = last_host_progress_percent;
    return true;
}

void SerialPrinting::set_host_time_to_end(uint32_t seconds) {
    last_host_time_to_end_s = seconds;
    last_host_time_to_end_ms = ticks_ms();
}

bool SerialPrinting::host_time_to_end(uint32_t &seconds, uint32_t now_ms) {
    if (rme_progress.valid(now_ms)) {
        seconds = rme_progress.seconds(now_ms);
        return true;
    }
    if (last_host_time_to_end_ms == 0) {
        return false;
    }

    const uint32_t validity_ms = std::max<uint32_t>(serial_printing_screen_timeout_ms(), 60 * 1000);
    if (ticks_diff(now_ms, last_host_time_to_end_ms + validity_ms) > 0) {
        return false;
    }

    const auto elapsed_ms = ticks_diff(now_ms, last_host_time_to_end_ms);
    const uint32_t elapsed_s = elapsed_ms > 0 ? elapsed_ms / 1000 : 0;
    seconds = elapsed_s < last_host_time_to_end_s ? last_host_time_to_end_s - elapsed_s : 0;
    return true;
}

void SerialPrinting::set_rme_progress(uint8_t percent, uint32_t seconds, bool paused) {
    rme_progress.set(percent, seconds, paused, ticks_ms());
}

bool SerialPrinting::rme_progress_active() {
    return rme_progress.valid(ticks_ms());
}

void SerialPrinting::set_host_tool_changes(uint32_t remaining, uint32_t total) {
    buddy::InterruptDisabler guard;
    tool_change_progress.set(remaining, total, ticks_ms());
}

void SerialPrinting::clear_host_tool_changes() {
    buddy::InterruptDisabler guard;
    tool_change_progress = {};
}

bool SerialPrinting::host_tool_changes(uint32_t &remaining, uint32_t &total, uint32_t now_ms) {
    if (!serial_remote_control::session_active()) {
        return false;
    }
    buddy::InterruptDisabler guard;
    if (!tool_change_progress.valid(now_ms)) {
        return false;
    }
    remaining = tool_change_progress.remaining;
    total = tool_change_progress.total;
    return true;
}

SerialPrintingUiMode SerialPrinting::ui_mode() {
    const auto mode = config_store().serial_print_ui_mode.get();
    if (static_cast<uint8_t>(mode) > static_cast<uint8_t>(SerialPrintingUiMode::_last)) {
        return SerialPrintingUiMode::progress;
    }
    return mode;
}

void remove_N_prefix(const char *&command) {
    while (*command == ' ') {
        ++command;
    }

    if (*command == 'N') {
        ++command;
        while (*command != ' ') {
            if (*command == '\0') {
                return;
            }
            ++command;
        }
        ++command;
    }
}

bool command_starts_with(const char *command, char letter, int code) {
    while (*command == ' ') {
        ++command;
    }

    if (*command == '\0') {
        return false;
    }

    if (*command != letter) {
        return false;
    }

    char *end = nullptr;
    const auto parsed_code = strtol(command + 1, &end, 10);
    return end != command + 1 && parsed_code == code && (*end == '\0' || *end == ' ' || *end == ';' || *end == '*');
}

bool find_param_int(const char *command, char param, int &value) {
    for (const char *p = command; *p != '\0' && *p != ';' && *p != '*'; ++p) {
        if (*p != param) {
            continue;
        }

        char *end = nullptr;
        const auto parsed = strtol(p + 1, &end, 10);
        if (end == p + 1) {
            continue;
        }

        value = parsed;
        return true;
    }

    return false;
}

bool has_flag_param(const char *command, char param) {
    // Parameters are whitespace-delimited for the commands handled here. Stop at G-code comments
    // and checksums so an explanatory comment cannot accidentally trigger an out-of-band action.
    for (const char *p = command; *p != '\0' && *p != ';' && *p != '*'; ++p) {
        if (*p == param && (p == command || p[-1] == ' ' || p[-1] == '\t')) {
            return true;
        }
    }
    return false;
}

bool m73_progress_is(const char *command, int target_progress) {
    if (!command_starts_with(command, 'M', 73)) {
        return false;
    }

    int progress = 0;
    return (find_param_int(command, 'P', progress) || find_param_int(command, 'Q', progress)) && progress == target_progress;
}

bool m73_print_start(const char *command) {
    if (!m73_progress_is(command, 0)) {
        return false;
    }

    int remaining = 0;
    return find_param_int(command, 'R', remaining) || find_param_int(command, 'S', remaining);
}

bool m73_finished(const char *command) {
    if (!m73_progress_is(command, 100)) {
        return false;
    }

    int remaining = 0;
    return (find_param_int(command, 'R', remaining) || find_param_int(command, 'S', remaining)) && remaining == 0;
}

bool blocking_startup_gcode(const char *command) {
    return command_starts_with(command, 'M', 109) // wait for hotend
        || command_starts_with(command, 'M', 190) // wait for bed
        || command_starts_with(command, 'M', 191); // wait for chamber
}

bool print_start_gcode(const char *command) {
    return command_starts_with(command, 'M', 75) || (config_store().serial_print_auto_start.get() && (m73_print_start(command) || blocking_startup_gcode(command)));
}

bool print_end_gcode(const char *command) {
    // M73 P100 R0 is progress telemetry and can arrive before all streamed end
    // gcode has been sent. Treat only M77 as an explicit print-end marker; hosts
    // without M77 still finish through the serial inactivity timeout.
    return command_starts_with(command, 'M', 77);
}

const char *command_arg(const char *command) {
    while (*command == ' ') {
        ++command;
    }

    if (*command == '\0') {
        return command;
    }

    ++command;
    while (*command >= '0' && *command <= '9') {
        ++command;
    }

    while (*command == ' ') {
        ++command;
    }

    return command;
}

bool ascii_iequals(char a, char b) {
    if (a >= 'A' && a <= 'Z') {
        a = a - 'A' + 'a';
    }
    if (b >= 'A' && b <= 'Z') {
        b = b - 'A' + 'a';
    }
    return a == b;
}

const char *find_case_insensitive(const char *haystack, const char *needle) {
    for (const char *h = haystack; *h; ++h) {
        const char *hp = h;
        const char *np = needle;
        while (*hp && *np && ascii_iequals(*hp, *np)) {
            ++hp;
            ++np;
        }
        if (*np == '\0') {
            return h;
        }
    }

    return nullptr;
}

bool parse_percent(const char *message, uint8_t &percent) {
    for (const char *p = message; *p != '\0' && *p != ';' && *p != '*'; ++p) {
        if (*p != '%') {
            continue;
        }

        const char *number_end = p;
        while (number_end > message && number_end[-1] == ' ') {
            --number_end;
        }

        const char *start = number_end;
        while (start > message && ((start[-1] >= '0' && start[-1] <= '9') || start[-1] == '.')) {
            --start;
        }
        if (start == number_end) {
            continue;
        }

        char *end = nullptr;
        const auto parsed = strtof(start, &end);
        if (end == number_end && parsed >= 0.0f && parsed <= 100.0f) {
            percent = static_cast<uint8_t>(std::min<float>(std::round(parsed), 100.0f));
            return true;
        }
    }

    return false;
}

void parse_octoprint_status_message(const char *command);

void parse_serial_host_progress(const char *command) {
    parse_octoprint_status_message(command);
}

bool parse_clock_seconds_after(const char *message, const char *marker, uint32_t &seconds_until) {
    const char *clock = find_case_insensitive(message, marker);
    if (!clock) {
        return false;
    }

    clock += strlen(marker);
    while (*clock == ' ' || *clock == ':' || *clock == '=') {
        ++clock;
    }

    char *end = nullptr;
    auto hour = strtol(clock, &end, 10);
    if (end == clock || *end != ':') {
        return false;
    }

    const char *minute_start = end + 1;
    auto minute = strtol(minute_start, &end, 10);
    if (end == minute_start || hour < 0 || hour > 23 || minute < 0 || minute > 59) {
        return false;
    }

    long second = 0;
    if (*end == ':') {
        const char *second_start = end + 1;
        second = strtol(second_start, &end, 10);
        if (end == second_start || second < 0 || second > 59) {
            return false;
        }
    }

    while (*end == ' ') {
        ++end;
    }

    if ((end[0] == 'P' || end[0] == 'p') && (end[1] == 'M' || end[1] == 'm')) {
        if (hour >= 1 && hour < 12) {
            hour += 12;
        }
    } else if ((end[0] == 'A' || end[0] == 'a') && (end[1] == 'M' || end[1] == 'm')) {
        if (hour == 12) {
            hour = 0;
        }
    }

    const time_t now = time(nullptr);
    tm now_tm {};
    if (!localtime_r(&now, &now_tm)) {
        return false;
    }

    const int now_seconds = now_tm.tm_hour * 60 * 60 + now_tm.tm_min * 60 + now_tm.tm_sec;
    const int target_seconds = hour * 60 * 60 + minute * 60 + second;
    int delta = target_seconds - now_seconds;
    if (delta < 0) {
        delta += 24 * 60 * 60;
    }

    seconds_until = std::max(delta, 1);
    return true;
}

bool parse_eta_seconds(const char *message, uint32_t &seconds) {
    if (parse_clock_seconds_after(message, "ets", seconds)) {
        return true;
    }

    return parse_clock_seconds_after(message, "eta", seconds);
}

bool parse_eta_minutes(const char *message, uint32_t &minutes) {
    uint32_t seconds = 0;
    if (!parse_eta_seconds(message, seconds)) {
        return false;
    }
    minutes = std::max<uint32_t>(seconds / 60, 1);
    return true;
}

bool parse_duration_seconds_after(const char *message, const char *marker, uint32_t &seconds) {
    const char *duration = find_case_insensitive(message, marker);
    if (!duration) {
        return false;
    }

    duration += strlen(marker);
    while (*duration == ' ' || *duration == ':' || *duration == '=') {
        ++duration;
    }

    {
        const char *p = duration;
        uint32_t parsed_seconds = 0;
        bool found_unit = false;
        while (*p != '\0') {
            while (*p == ' ') {
                ++p;
            }

            char *end = nullptr;
            const auto value = strtol(p, &end, 10);
            if (end == p || value < 0) {
                break;
            }

            while (*end == ' ') {
                ++end;
            }

            uint32_t multiplier = 0;
            if (*end == 'h' || *end == 'H') {
                multiplier = 60 * 60;
            } else if (*end == 'm' || *end == 'M') {
                multiplier = 60;
            } else if (*end == 's' || *end == 'S') {
                multiplier = 1;
            } else {
                break;
            }

            parsed_seconds += static_cast<uint32_t>(value) * multiplier;
            found_unit = true;
            p = end + 1;
        }

        if (found_unit) {
            seconds = parsed_seconds;
            return true;
        }
    }

    long values[3] = {};
    size_t value_count = 0;
    const char *p = duration;
    while (value_count < 3) {
        char *end = nullptr;
        values[value_count] = strtol(p, &end, 10);
        if (end == p || values[value_count] < 0) {
            break;
        }
        ++value_count;
        if (*end != ':') {
            break;
        }
        p = end + 1;
    }

    switch (value_count) {
    case 1:
        seconds = values[0] * 60;
        return true;
    case 2:
        seconds = values[0] * 60 + values[1];
        return true;
    case 3:
        seconds = values[0] * 60 * 60 + values[1] * 60 + values[2];
        return true;
    default:
        return false;
    }
}

bool parse_etl_seconds(const char *message, uint32_t &seconds) {
    return parse_duration_seconds_after(message, "etl", seconds)
        || parse_duration_seconds_after(message, "time left", seconds)
        || parse_duration_seconds_after(message, "remaining", seconds);
}

bool octoprint_status_print_start(const char *command) {
    if (!command_starts_with(command, 'M', 117)) {
        return false;
    }

    const char *message = command_arg(command);

    uint8_t percent = 0;
    if (!parse_percent(message, percent) || percent != 0) {
        return false;
    }

    uint32_t seconds = 0;
    return parse_etl_seconds(message, seconds) || parse_eta_seconds(message, seconds);
}

void parse_octoprint_status_message(const char *command) {
    if (SerialPrinting::rme_progress_active()) {
        return;
    }
    if (!command_starts_with(command, 'M', 117)) {
        return;
    }

    const char *message = command_arg(command);
    M73_Params params;

    uint8_t percent = 0;
    // A repeated startup-style "0%" host message is not useful progress data.
    // Leave streamed M73 P/R values in control until the host reports progress.
    if (parse_percent(message, percent) && percent > 0) {
        params.standard_mode.percentage = percent;
        SerialPrinting::set_host_progress_percent(percent);
    }

    uint32_t remaining_seconds = 0;
    if (parse_etl_seconds(message, remaining_seconds)) {
        params.standard_mode.time_to_end = remaining_seconds;
        SerialPrinting::set_host_time_to_end(remaining_seconds);
    } else {
        uint32_t eta_seconds = 0;
        if (parse_eta_seconds(message, eta_seconds)) {
            params.standard_mode.time_to_end = eta_seconds;
            SerialPrinting::set_host_time_to_end(eta_seconds);
        }
    }

    if (params != M73_Params {}) {
        M73_PE_no_parser(params);
    }
}

bool SerialPrinting::serial_command_hook(const char *command) {
    // never enter serial printing in developer mode as it breaks live debugging
    if (option::developer_mode) {
        return true;
    }

    remove_N_prefix(command);

#if HAS_LOADCELL()
    // Host display/progress plugins may bypass the normal ok window and inject
    // numbered M117/M73 updates while the long-running M976 still owns the
    // foreground command. Do not let cosmetic traffic fill the small Marlin
    // queue and overflow USB RX. Preserve its UI information, advance the
    // numbered protocol normally, and acknowledge it immediately.
    if (buddy::extrusion_calibration::calibration_command_active()
        && (command_starts_with(command, 'M', 117) || command_starts_with(command, 'M', 73))) {
        last_serial_indicator_ms = ticks_ms();
        parse_serial_host_progress(command);
        SERIAL_ECHOLNPGM("ok");
        return false;
    }
#endif

#if HAS_WASTEBIN_FILL_TRACKING()
    // The full-bin handler blocks normal G-code execution to preserve the print queue. Consume the
    // reset and subsequent host resume directly from the serial receive path so they cannot sit
    // behind that queue. All other M1986/M602 commands retain their normal behavior.
    if (command_starts_with(command, 'M', 1986)) {
        if (has_flag_param(command, 'R') && WastebinWatcher::instance().serial_reset_and_hold_for_resume()) {
            auto &watcher = WastebinWatcher::instance();
            SERIAL_ECHOLNPAIR("PURGE_BUCKET pellets=", watcher.fill_level(),
                " threshold=", watcher.pause_threshold(), " capacity=", watcher.capacity());
            SERIAL_ECHOLNPGM("ok");
            return false;
        }
    }
    if (command_starts_with(command, 'M', 602)
        && WastebinWatcher::instance().serial_resume_after_reset()) {
        SERIAL_ECHOLNPGM("ok");
        return false;
    }
#endif

#if HAS_SIDE_LEDS()
    // Host polling/progress updates can arrive continuously while the printer is idle.
    // Treat idle serial commands as activity, but not streamed print moves:
    // those would immediately cancel RME Off on the next G1. Passive status
    // traffic must not keep the LEDs awake forever either.
    if (rme_light_mode::serial_commands_wake_lights(marlin_server::serial_print_active())
        && !rme_passive_command::keeps_idle(command)) {
        leds::SideStripHandler::instance().activity_ping();
    }
#endif

    if (marlin_server::serial_print_preparing()) {
        // Late helper-script M73/M117 traffic cannot complete the real job
        // while the host is validating its approved mapping.
        if (command_starts_with(command, 'M', 75) || command_starts_with(command, 'M', 77)) {
            SERIAL_ECHOLNPGM("ok");
            return false;
        }
        return true;
    }
    if (marlin_server::serial_print_active()) {
        last_serial_indicator_ms = ticks_ms();
        parse_serial_host_progress(command);
        if (print_end_gcode(command)) {
#if HAS_SIDE_LEDS()
            leds::SideStripHandler::instance().print_finished_ping();
#endif
            marlin_server::serial_print_finalize();
            SERIAL_ECHOLNPGM("ok");
            return false;
        }
        return true;
    }

    if (print_start_gcode(command) || octoprint_status_print_start(command)) {
        // Progress plugins may send M73/M117 while the host holds the file.
        if (rme_preflight::pending()) {
            return true;
        }
        // When a host streams startup G-code, blocking heater waits such as M109 or M190 can be in progress
        // before M75/M73 arrives. That is still a serial print start, not an unrelated busy state.
        if (!printer_state::remote_print_ready(true)) {
            if (printer_state::get_state(false) != printer_state::DeviceState::Busy || marlin_server::is_printing()) {
                return true;
            }
        }

        if (!printer_lock::serial_print_start_allowed()) {
            return false;
        }
        last_serial_indicator_ms = ticks_ms();
        reset_host_progress();
        marlin_server::serial_print_start();
        parse_serial_host_progress(command);
    }

    return true;
}
