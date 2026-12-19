#pragma once

#include <rme_protocol_parser.hpp>

namespace rme_preflight {

// A stage and a job ID are both required on replies: a delayed "Print" from
// compatibility must never also approve the following wastebin warning.
enum class Stage : uint8_t {
    idle,
    loading,
    update,
    warning,
    fatal,
    bucket,
    mapped_warning,
    mapped_fatal,
    parking,
    empty,
    ready,
    cancelled,
};

constexpr const char *name(Stage stage) {
    constexpr const char *names[] = { "idle", "loading", "update", "warning", "fatal", "bucket", "mapped_warning", "mapped_fatal", "parking", "empty", "ready", "cancelled" };
    static_assert(std::size(names) == static_cast<unsigned>(Stage::cancelled) + 1);
    return names[static_cast<unsigned>(stage)];
}

struct Request {
    uint32_t id = 0;
    uint16_t count = 0;
    uint16_t next = 0;
    Stage stage = Stage::idle;
    bool ignore_bucket = false;
    bool mapping_required = false;

    bool pending() const {
        return stage >= Stage::loading && stage < Stage::ready;
    }
    bool preview() const {
        return stage >= Stage::update && stage <= Stage::mapped_fatal;
    }
    bool matches(uint32_t candidate) const {
        return candidate && candidate == id;
    }
    bool accepts(uint32_t candidate, std::string_view expected, std::string_view action) const {
        if (!matches(candidate) || expected != name(stage)) {
            return false;
        }
        switch (stage) {
        case Stage::update:
            return action == "continue";
        case Stage::warning:
        case Stage::mapped_warning:
            return action == "print" || action == "abort";
        case Stage::fatal:
        case Stage::mapped_fatal:
            return action == "abort";
        case Stage::bucket:
            return action == "print" || action == "empty" || action == "ignore";
        case Stage::empty:
            return action == "done";
        default:
            return false;
        }
    }
};

// No generic command forwarding. Accept only printable compatibility metadata
// and feed it to GCodeInfo, never to a command queue or Marlin parser.
inline bool valid_metadata(std::string_view line) {
    if (line.size() < 7 || line.size() > 80 || line.find_first_of(";*") != line.npos) {
        return false;
    }
    for (unsigned char c : line) {
        if (c < ' ' || c > '~') {
            return false;
        }
    }
    return (line.starts_with("M115 U") && line[6] >= '0' && line[6] <= '9')
        || (line.starts_with("M862.") && line[5] >= '1' && line[5] <= '6' && line[6] == ' ' && line.size() > 7);
}

bool handle(std::string_view command, bool review_active);
void tick();
bool pending();
bool owns_top();
bool ready(uint32_t id);
bool can_prepare(uint32_t id);
void mapping_committed(uint32_t id);
bool check_mapping(uint32_t id);
void report_mapping_check();
bool take_ignore(uint32_t id);
bool begin_empty(uint32_t id);
void empty_finished(uint32_t id, bool confirmed);

} // namespace rme_preflight
