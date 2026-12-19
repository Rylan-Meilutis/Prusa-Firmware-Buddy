#include "rme_preflight.hpp"
#include <cstdio>

#include <marlin_print_preview.hpp>
#include <marlin_server.hpp>
#include <common/marlin_vars.hpp>
#include <printer_lock.hpp>
#include <serial_remote_control.hpp>
#include <Marlin/src/core/serial.h>
#include <option/has_wastebin_fill_tracking.h>
#if HAS_WASTEBIN_FILL_TRACKING()
    #include <feature/wastebin_watcher/wastebin_watcher.hpp>
    #include <fsm/wastebin_emptying_phases.hpp>
#endif

namespace rme_preflight {
namespace {
    using Phase = PhasesPrintPreview;
    using Level = buddy::compatibility_checks::CompatibilityLevel;
    using Report = buddy::gcode_compatibility::CompatibilityReport;

    Request request;
    uint32_t opened_ms;
    const char *reasons[6];

    Phase phase() {
        switch (request.stage) {
        case Stage::update:
            return Phase::new_firmware_available;
        case Stage::warning:
        case Stage::mapped_warning:
            return Phase::gcode_incompatible_warning;
#if HAS_WASTEBIN_FILL_TRACKING()
        case Stage::bucket:
            return Phase::wastebin_overfill_warning;
#endif
        default:
            return Phase::gcode_incompatible_fatal;
        }
    }

    void report() {
        SERIAL_ECHOPGM("RME_PREFLIGHT id=");
        SERIAL_ECHO(request.id);
        SERIAL_ECHOPGM(" state=");
        SERIAL_ECHO(name(request.stage));
        if (request.stage == Stage::loading) {
            SERIAL_ECHOPGM(" next=");
            SERIAL_ECHO(request.next);
        } else if (request.stage == Stage::update) {
            SERIAL_ECHOPGM(" version=");
            SERIAL_ECHO(GCodeInfo::getInstance().info().latest_fw_version.data());
        } else if (request.stage == Stage::warning || request.stage == Stage::fatal
            || request.stage == Stage::mapped_warning || request.stage == Stage::mapped_fatal) {
            SERIAL_ECHOPGM(" reason=\"");
            for (const char *reason : reasons) {
                if (!reason) {
                    break;
                }
                if (reason != reasons[0]) {
                    SERIAL_ECHOPGM("; ");
                }
                SERIAL_ECHO(reason);
            }
            SERIAL_ECHOPGM("\"");
        }
#if HAS_WASTEBIN_FILL_TRACKING()
        if (request.stage == Stage::bucket) {
            const auto &bin = WastebinWatcher::instance();
            SERIAL_ECHOPGM(" fill=");
            SERIAL_ECHO(bin.fill_level());
            SERIAL_ECHOPGM(" capacity=");
            SERIAL_ECHO(bin.capacity());
            SERIAL_ECHOPGM(" threshold=");
            SERIAL_ECHO(bin.pause_threshold());
            SERIAL_ECHOPGM(" projected=");
            SERIAL_ECHO(bin.projected_print_fill().value_or(0.f));
        }
#endif
        SERIAL_EOL();
    }

    void change(Stage next) {
        const bool had_preview = request.preview() && marlin_server::is_current_phase(phase(), false);
        request.stage = next;
        if (request.preview()) {
            if (had_preview) {
                marlin_server::fsm_change(phase());
            } else {
                marlin_server::fsm_create(phase());
            }
        } else if (had_preview) {
            marlin_server::fsm_destroy(ClientFSM::PrintPreview);
        }
        report();
    }

    void check_bucket() {
#if HAS_WASTEBIN_FILL_TRACKING()
        if (WastebinWatcher::instance().print_will_overfill()) {
            change(Stage::bucket);
            return;
        }
#endif
        change(Stage::ready);
    }

    void check_compatibility(bool mapped = false) {
        Report checks;
        checks.generate_for_preview();
        const auto level = checks.compatibility_level();
        if (level == Level::fully_compatible) {
            if (!mapped) {
                check_bucket();
            }
            return;
        }
        // Put the blocking reason first even when there are many lesser reminders.
        std::fill_n(reasons, std::size(reasons), nullptr);
        size_t count = 0;
        checks.visit_failed_checks([&](const Report::FailedCheck &check) {
            if (count < std::size(reasons) && check.meta->evaluate_compatibility() == level) {
                reasons[count++] = check.meta->title;
            }
            return count < std::size(reasons);
        },
            Report::AggregateTools::yes);
        const bool fatal = level == Level::fatal_incompatibility;
        change(mapped ? (fatal ? Stage::mapped_fatal : Stage::mapped_warning) : (fatal ? Stage::fatal : Stage::warning));
    }

    void respond(Response response) {
        if (response == Response::Abort) {
            change(Stage::cancelled);
        } else if (request.stage == Stage::update && response == Response::Continue) {
            check_compatibility();
        } else if (request.stage == Stage::warning && response == Response::Print) {
            check_bucket();
        } else if (request.stage == Stage::mapped_warning && response == Response::Print) {
            change(Stage::ready);
#if HAS_WASTEBIN_FILL_TRACKING()
        } else if (request.stage == Stage::bucket) {
            if (response == Response::Empty) {
                // The normal M1986 path owns parking and confirmation. Never
                // interpret an empty queue or a timer as an emptied bucket.
                char command[20];
                std::snprintf(command, sizeof(command), "M1986 I%lu", static_cast<unsigned long>(request.id));
                change(marlin_server::enqueue_gcode_try(command) ? Stage::parking : Stage::cancelled);
            } else if (response == Response::Ignore || response == Response::Print) {
                request.ignore_bucket = response == Response::Ignore;
                change(Stage::ready);
            }
#endif
        }
    }

    bool has_dialog() {
        return marlin_server::has_open_fsm();
    }

    bool available() {
        return serial_remote_control::session_active() && !printer_lock::locked()
            && marlin_server::printer_idle() && !marlin_server::serial_print_active()
            && marlin_vars().print_state != marlin_server::State::Paused;
    }

    void error(uint32_t id, const char *code) {
        SERIAL_ECHOPGM("echo:RME_ERROR workflow=preflight code=");
        SERIAL_ECHO(code);
        SERIAL_ECHOPGM(" id=");
        SERIAL_ECHOLN(id);
    }
} // namespace

bool pending() {
    // Continue blocking implicit M73/M117 startup between approval and PREPARE.
    return request.pending() || request.stage == Stage::ready;
}

bool ready(uint32_t id) {
    return request.matches(id) && request.stage == Stage::ready;
}

bool can_prepare(uint32_t id) {
    return (ready(id) && !request.mapping_required && !has_dialog())
        || (!pending() && !request.matches(id));
}

void mapping_committed(uint32_t id) {
    if (ready(id)) {
        request.mapping_required = false;
    }
}

bool take_ignore(uint32_t id) {
    const bool ignore = ready(id) && request.ignore_bucket;
    request = {};
    return ignore;
}

bool owns_top() {
#if HAS_WASTEBIN_FILL_TRACKING()
    if (request.stage == Stage::parking || request.stage == Stage::empty) {
        return marlin_server::is_current_phase(PhaseWastebinEmptying::prompt_empty, true);
    }
#endif
    return request.preview() && marlin_server::is_current_phase(phase(), true);
}

bool check_mapping(uint32_t id) {
    if (ready(id)) {
        GCodeInfo::getInstance().begin_mapped_review();
        check_compatibility(true);
        return !ready(id);
    }
    return false;
}

void report_mapping_check() {
    if (request.stage == Stage::mapped_warning || request.stage == Stage::mapped_fatal) {
        report();
    }
}

bool begin_empty(uint32_t id) {
    // A queued empty request may outlive the print, lease or earlier approval.
    if (!request.matches(id) || request.stage != Stage::parking) {
        return false;
    }
    if (!available() || has_dialog()) {
        change(Stage::cancelled);
        return false;
    }
    return true;
}

void empty_finished(uint32_t id, bool confirmed) {
    if (request.matches(id) && (request.stage == Stage::empty || request.stage == Stage::parking)) {
        change(confirmed && available() ? Stage::ready : Stage::cancelled);
    }
}

void tick() {
    if (!pending()) {
        return;
    }
    if (!available() || (request.preview() && !marlin_server::is_current_phase(phase(), false))) {
        change(Stage::cancelled);
        return;
    }
    if (request.stage == Stage::parking && owns_top()) {
        change(Stage::empty);
    } else if (request.preview() && owns_top()) {
        const auto response = marlin_server::get_response_from_phase(phase());
        if (response != Response::_none) {
            respond(response);
        } else if (request.stage == Stage::update && ticks_ms() - opened_ms >= PrintPreview::new_firmware_timeout_ms) {
            respond(Response::Continue);
        }
    }
}

bool handle(const std::string_view command, const bool review_active) {
    constexpr std::string_view prefix = "@RME PREFLIGHT ";
    if (!command.starts_with(prefix)) {
        return false;
    }
    using namespace rme_protocol;
    const auto action = command.substr(prefix.size());
    const auto id = unsigned_number(command, "id").value_or(0);
    if (!id || id > INT32_MAX || !serial_remote_control::session_active()) {
        error(id, "invalid_id_or_session");
    } else if (action_is(action, "BEGIN")) {
        if (request.matches(id)) {
            report();
            return true;
        }
        const auto count = unsigned_number(command, "count");
        const auto used = unsigned_number(command, "used");
        const auto changes = unsigned_number(command, "changes");
        const auto mapping = unsigned_number(command, "mapping");
        if (!count || *count > GCodeInfo::search_first_x_gcodes || !used || !*used
            || *used >= (1u << GcodeToolIndex::count) || !mapping || *mapping > 1
            || (value(command, "changes") && (!changes || *changes > UINT16_MAX))) {
            error(id, "invalid_metadata");
            return true;
        }
        if (review_active || pending() || !available()) {
            error(id, "printer_busy");
            return true;
        }
        marlin_server::dismiss_print_result();
        if (has_dialog()) {
            error(id, "printer_busy");
            return true;
        }
        request = { id, static_cast<uint16_t>(*count) };
        request.mapping_required = *mapping;
        GCodeInfo::getInstance().begin_serial_preview(*used, changes, *mapping);
        change(Stage::loading);
    } else if (!request.matches(id)) {
        error(id, "stale_id");
    } else if (action_is(action, "QUERY")) {
        report();
    } else if (action_is(action, "CANCEL")) {
        change(Stage::cancelled);
    } else if (!available()) {
        error(id, "printer_busy");
    } else if (action_is(action, "LINE") && request.stage == Stage::loading) {
        auto data = percent_decode<GcodeBuffer::Container {}.size()>(value(command, "data").value_or(""));
        if (!data || !valid_metadata(data->data()) || request.next >= request.count
            || unsigned_number(command, "n") != request.next || has_dialog()) {
            error(id, "invalid_line");
            change(Stage::cancelled);
        } else {
            GCodeInfo::getInstance().parse_serial_preview_line(*data);
            ++request.next;
        }
    } else if (action_is(action, "SHOW") && request.stage == Stage::loading) {
        if (request.next != request.count || has_dialog()) {
            error(id, "incomplete_or_busy");
            change(Stage::cancelled);
        } else if (PrintPreview::show_firmware_notice()) {
            opened_ms = ticks_ms();
            change(Stage::update);
        } else {
            check_compatibility();
        }
    } else if (action_is(action, "RESPOND")) {
        const auto reply = value(command, "action").value_or("");
        // Give an already queued LCD response precedence. A phase change
        // invalidates this reply, including Print followed by another Print.
        if (request.preview() && owns_top()) {
            const auto response = marlin_server::get_response_from_phase(phase());
            if (response != Response::_none) {
                respond(response);
                return true;
            }
        }
        if (!request.accepts(id, value(command, "stage").value_or(""), reply) || !owns_top()) {
            report(); // Opposite screen already responded, or is covered by a safety dialog.
            return true;
        }
#if HAS_WASTEBIN_FILL_TRACKING()
        if (reply == "done") {
            marlin_server::set_response(EncodedFSMResponse {
                .response = FSMResponseVariant::make(Response::Done),
                .fsm_and_phase = PhaseWastebinEmptying::prompt_empty,
            });
            return true;
        }
#endif
        respond(reply == "continue" ? Response::Continue
                : reply == "print"  ? Response::Print
                : reply == "empty"  ? Response::Empty
                : reply == "ignore" ? Response::Ignore
                                    : Response::Abort);
    } else {
        error(id, "invalid_stage");
    }
    return true;
}

} // namespace rme_preflight
