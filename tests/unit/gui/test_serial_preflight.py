"""Run the production serial preflight dispatcher with a deterministic printer."""
import unittest

import test_serial_pause_recovery as fixture


class SerialPreflight(unittest.TestCase):
    run_cpp = fixture.SerialPauseRecovery.run_cpp

    def test_two_screen_preview_transaction(self):
        source = (fixture.ROOT / "src/common/rme_preflight.cpp").read_text()
        self.run_cpp(r'''
#include <rme_preflight.hpp>
#include <cassert>
#include <cstdio>
#include <string>
#include <vector>
#include <cstring>
#define HAS_WASTEBIN_FILL_TRACKING() 1
#define SERIAL_ECHO(x) (void)(x)
#define SERIAL_ECHOPGM(x) (void)(x)
#define SERIAL_ECHOLN(x) (void)(x)
#define SERIAL_EOL()
enum class PhasesPrintPreview {
    none, new_firmware_available, gcode_incompatible_warning,
    gcode_incompatible_fatal, wastebin_overfill_warning, other
};
enum class ClientFSM { PrintPreview };
enum class Response { _none, Continue, Abort, Print, Empty, Ignore, Done };
enum class PhaseWastebinEmptying { prompt_empty };
struct FSMResponseVariant { static Response make(Response x) {return x;} };
struct EncodedFSMResponse {Response response; PhaseWastebinEmptying fsm_and_phase;};
namespace buddy::compatibility_checks {
enum class CompatibilityLevel { fully_compatible, compatible_with_reminder, fatal_incompatibility };
}
using Severity = buddy::compatibility_checks::CompatibilityLevel;
Severity level{};
namespace buddy::gcode_compatibility {
struct CompatibilityReport {
    enum class AggregateTools {yes};
    struct Meta {
        const char *title = "Printer model";
        Severity evaluate_compatibility() const {return level;}
    };
    struct FailedCheck {const Meta *meta;};
    void generate_for_preview() {}
    Severity compatibility_level() const {return level;}
    void visit_failed_checks(auto callback, AggregateTools) {
        static const Meta meta;
        for (int i=0;i<12 && callback(FailedCheck{&meta});++i) {}
    }
};
}
struct GcodeBuffer {using Container=std::array<char,81>;};
struct GcodeToolIndex {static constexpr int count=8;};
struct GCodeInfo {
    static constexpr unsigned search_first_x_gcodes=200;
    std::string latest_fw_version="9.3.0";
    std::vector<std::string> lines;
    bool mapped=false;
    uint32_t tools;
    std::optional<uint32_t> total;
    static GCodeInfo &getInstance(){static GCodeInfo g;return g;}
    auto &info(){return *this;}
    void begin_serial_preview(uint32_t used,std::optional<uint32_t> changes,bool) {
        tools=used; total=changes; mapped=false; lines.clear();
    }
    void parse_serial_preview_line(GcodeBuffer::Container &v){lines.emplace_back(v.data());}
    void begin_mapped_review(){mapped=true;}
};
bool update=false, overfill=false, session=true, locked=false;
bool park_ok=true, bucket_visible=false, covered=false;
int done=0, parks=0;
uint32_t clock_ms=0;
uint32_t ticks_ms(){return clock_ms;}
struct PrintPreview {
    static constexpr unsigned new_firmware_timeout_ms=30000;
    static bool show_firmware_notice(){return update;}
};
struct WastebinWatcher {
    static WastebinWatcher &instance(){static WastebinWatcher bin;return bin;}
    bool print_will_overfill() const {return overfill;}
    int fill_level() const {return 480;}
    int capacity() const {return 500;}
    int pause_threshold() const {return 490;}
    std::optional<float> projected_print_fill() const {return 40.f;}
};
namespace serial_remote_control {bool session_active(){return session;}}
namespace printer_lock {bool locked(){return ::locked;}}
using Phase = PhasesPrintPreview;
Phase front=Phase::none;
Response lcd=Response::_none;
namespace marlin_server {
enum class State {Idle, Paused};
bool printer_idle(){return true;}
bool serial_print_active(){return false;}
bool has_open_fsm(){return front!=Phase::none || bucket_visible || covered;}
bool is_current_phase(Phase p,bool top){return front==p && !(top && covered);}
bool is_current_phase(PhaseWastebinEmptying,bool top){return bucket_visible && !(top && covered);}
void dismiss_print_result(){}
void fsm_change(Phase p){front=p;lcd=Response::_none;}
void fsm_create(Phase p){assert(!has_open_fsm());fsm_change(p);}
void fsm_destroy(ClientFSM){assert(front!=Phase::other);front=Phase::none;}
std::string queued;
bool enqueue_gcode_try(std::string_view v){queued=v;++parks;return park_ok;}
Response get_response_from_phase(Phase p){
    assert(is_current_phase(p,true));auto r=lcd;lcd=Response::_none;return r;
}
void set_response(EncodedFSMResponse r){assert(bucket_visible && r.response==Response::Done);++done;}
}
struct {marlin_server::State print_state=marlin_server::State::Idle;} vars;
auto &marlin_vars(){return vars;}
''' + source[source.index("namespace rme_preflight {"):] + r'''
using namespace rme_preflight;
using marlin_server::queued;
void send(std::string_view command){assert(handle(command,false));}
int main() {
    assert(!handle("G28",false));
    auto &g=GCodeInfo::getInstance();
    const auto begin="@RME PREFLIGHT BEGIN id=1 count=1 used=5 changes=20 mapping=1";
    locked=true;send(begin);assert(!pending());
    locked=false;covered=true;send(begin);assert(!pending());
    covered=false;handle(begin,true);assert(!pending());
    send(begin);assert(pending() && !ready(1) && !can_prepare(1));
    assert(g.tools==5 && g.total==20);
    send("@RME PREFLIGHT LINE id=1 n=0 data=M862.3%20P%22COREONEINDX%22");
    send(begin);assert(g.lines.size()==1 && g.lines[0]=="M862.3 P\"COREONEINDX\"");
    update=overfill=true;level=Severity::compatible_with_reminder;
    send("@RME PREFLIGHT SHOW id=1");
    assert(front==Phase::new_firmware_available);
    clock_ms=30000;tick();assert(front==Phase::gcode_incompatible_warning);
    clock_ms+=60000;tick();assert(!ready(1));
    auto approve="@RME PREFLIGHT RESPOND id=1 stage=warning action=print";
    covered=true;send(approve);assert(front==Phase::gcode_incompatible_warning);
    covered=false;lcd=Response::Print;send(approve);
    assert(front==Phase::wastebin_overfill_warning);
    send(approve);
    send("@RME PREFLIGHT RESPOND id=2 stage=bucket action=ignore");
    assert(front==Phase::wastebin_overfill_warning && !ready(1));
    send("@RME PREFLIGHT RESPOND id=1 stage=bucket action=empty");
    assert(!ready(1) && parks==1 && front==Phase::none);
    assert(queued=="M1986 I1" && !begin_empty(2) && begin_empty(1));
    auto confirm="@RME PREFLIGHT RESPOND id=1 stage=empty action=done";
    send(confirm);assert(!done);
    bucket_visible=true;tick();send(confirm);assert(done==1 && !ready(1));
    bucket_visible=false;empty_finished(2,true);assert(!ready(1));
    empty_finished(1,true);assert(ready(1) && !can_prepare(1));
    assert(check_mapping(1) && g.mapped);
    send(approve);assert(!ready(1)); // replay cannot confirm mapped warning
    send("@RME PREFLIGHT RESPOND id=1 stage=mapped_warning action=print");
    mapping_committed(2);assert(!can_prepare(1));
    mapping_committed(1);assert(can_prepare(1) && !can_prepare(2));
    assert(!take_ignore(1) && !pending());

    update=false;level=Severity::fatal_incompatibility;
    send("@RME PREFLIGHT BEGIN id=2 count=0 used=1 mapping=0");
    send("@RME PREFLIGHT SHOW id=2");
    assert(front==Phase::gcode_incompatible_fatal);
    send("@RME PREFLIGHT RESPOND id=2 stage=fatal action=print");
    assert(!can_prepare(2) && pending());
    lcd=Response::Abort;tick();assert(!pending() && !can_prepare(2));
    level=Severity::fully_compatible;
    send("@RME PREFLIGHT BEGIN id=3 count=0 used=1 mapping=0");
    send("@RME PREFLIGHT SHOW id=3");
    lcd=Response::Ignore;tick();assert(can_prepare(3));
    assert(take_ignore(3) && !take_ignore(3));
    send("@RME PREFLIGHT BEGIN id=4 count=1 used=1 mapping=0");
    send("@RME PREFLIGHT SHOW id=4");assert(!can_prepare(4));
    send("@RME PREFLIGHT BEGIN id=5 count=1 used=1 mapping=0");
    send("@RME PREFLIGHT LINE id=5 n=1 data=M115%20U9.3.0");
    assert(!pending() && !can_prepare(5) && g.lines.empty());
    send("@RME PREFLIGHT BEGIN id=6 count=0 used=1 mapping=0");
    send("@RME PREFLIGHT SHOW id=6");
    front=Phase::other;tick();assert(front==Phase::other && !can_prepare(6));
    front=Phase::none;
    send("@RME PREFLIGHT BEGIN id=7 count=0 used=1 mapping=0");
    send("@RME PREFLIGHT SHOW id=7");
    session=false;tick();assert(front==Phase::none && !pending() && !can_prepare(7));
    session=true;
    send("@RME PREFLIGHT BEGIN id=8 count=0 used=1 mapping=0");
    send("@RME PREFLIGHT SHOW id=8");park_ok=false;
    lcd=Response::Empty;tick();assert(!pending() && !can_prepare(8));
    park_ok=true;
    send("@RME PREFLIGHT BEGIN id=9 count=0 used=1 mapping=0");
    send("@RME PREFLIGHT SHOW id=9");
    lcd=Response::Empty;tick();assert(queued=="M1986 I9");
    send("@RME PREFLIGHT CANCEL id=9");
    assert(!begin_empty(9) && !can_prepare(9));
    send("@RME PREFLIGHT BEGIN id=10 count=0 used=1 mapping=0");
    send("@RME PREFLIGHT SHOW id=10");
    lcd=Response::Empty;tick();assert(queued=="M1986 I10");
    locked=true;assert(!begin_empty(10) && !pending());
}
''')
