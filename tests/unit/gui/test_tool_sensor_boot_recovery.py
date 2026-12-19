"""Execute the production boot loop with silent/absent/faulted sensor models."""
import pathlib
import shutil
import subprocess
import tempfile
import unittest


class ToolSensorBootRecoveryTests(unittest.TestCase):

    def test_required_sensor_recovers_or_reports_error_without_being_skipped(
            self):
        compiler = shutil.which("c++")
        if not compiler:
            self.skipTest("C++ compiler unavailable")
        root = pathlib.Path(__file__).resolve().parents[3]
        source = (root / "src/puppies/puppy_task.cpp").read_text()
        start = source.index("    struct CyphalNodeWait {")
        function = source[start:source.index("} // namespace", start)]
        for marker in ("[[nodiscard]] static bool wait_for_cyphal_node(",
                       "constexpr CyphalNodeWait tool_offset_sensor_wait"):
            start = source.index(marker)
            function += source[start:source.index("\n#endif", start)] + "\n"
        code = r'''
#include <cassert>
#include <optional>
#include <stdexcept>
#include "tool_sensor_bootstrap_policy.hpp"
#define HAS_XBUDDY_EXTENSION() 1
#define HAS_XL_CAN() 0
#define log_error(...) ((void)0)
using buddy::puppies::ToolSensorBootstrapDeadline;
namespace xbuddy_extension {
enum class NodeState { unknown, verify, flash, ready };
enum class NodeName { cz_prusa3d_honeybee_tool_offset_sensor };
int firmware_file_id(NodeName) { return 1; }
}
enum class CommunicationStatus { OK, ERROR };
struct PuppyModbus {};
static unsigned heartbeats = 0;
void keep_modbus_puppies_alive(PuppyModbus &, uint32_t &) { ++heartbeats; }
enum class ErrCode { ERR_SYSTEM_PUPPY_NOT_RESPONDING };
void fatal_error(ErrCode, const char *) { throw std::runtime_error("sensor absent"); }
enum class BootstrapStage { tool_offset_sensor_unknown, tool_offset_sensor_verify, tool_offset_sensor_flash, tool_offset_sensor_ready };
static uint32_t clock_ms = 0;
static int error_source = 0;
static bool xbe_requires_reset = false;
static bool enabled = false;
static auto state = xbuddy_extension::NodeState::verify;
struct CyphalNodeTableHost {
 auto get_node_state(xbuddy_extension::NodeName) const {return state;}
};
const CyphalNodeTableHost &cyphal_node_table() {static CyphalNodeTableHost table; return table;}
uint32_t ticks_ms() { return clock_ms; }
int32_t ticks_diff(uint32_t a, uint32_t b) { return int32_t(a - b); }
void bootstrap_state_set(int, BootstrapStage) {}
void puppy_run_timeout() { throw std::runtime_error("sensor startup error"); }
struct Bridge {
    int file_id = 1;
    int get_flash_file_id() { return file_id; }
    CommunicationStatus refresh(PuppyModbus &) {
        clock_ms += 1000;
        return error_source == 1 ? CommunicationStatus::ERROR : CommunicationStatus::OK;
    }
    uint8_t get_flash_progress_percent() { return 10; }
} bridge;
Bridge &cyphal_bridge_host() { return bridge; }
struct Sensor {
    CommunicationStatus initial_scan(PuppyModbus &) { assert(enabled); return error_source == 2 ? CommunicationStatus::ERROR : CommunicationStatus::OK; }
    auto get_node_state() { return state; }
    void set_enabled(bool value) { enabled = value; }
} tool_offset_sensor;
''' + function + r'''
int main() {
    PuppyModbus bus;
    auto assert_failure = [&] {
        xbe_requires_reset = false;
        assert(!wait_for_tool_offset_sensor(bus));
        assert(xbe_requires_reset);
        assert(!enabled);
    };
    auto assert_terminal = [&] {
        bool reported = false;
        try { (void)wait_for_tool_offset_sensor(bus); }
        catch (const std::runtime_error &) { reported = true; }
        assert(reported && !enabled);
    };
    auto successful_boot = [&] {
        state = xbuddy_extension::NodeState::ready;
        error_source = 0;
        assert(wait_for_tool_offset_sensor(bus));
        assert(enabled);
        enabled = false;
    };
    assert_failure(); assert_failure(); assert_terminal(); // Silent verifying node.
    assert(clock_ms == 45000 && heartbeats == 45);
    successful_boot(); // Successful boot resets the consecutive failure count.
    state = xbuddy_extension::NodeState::flash;
    const auto flash_start = clock_ms;
    assert_failure(); assert_failure(); assert_terminal(); // Stalled flashing.
    assert(clock_ms - flash_start == 3 * 61000);
    successful_boot(); state = xbuddy_extension::NodeState::flash;
    bridge.file_id = 2; // Flashing a different node must not extend this deadline.
    const auto unrelated = clock_ms;
    assert_failure();
    assert(clock_ms - unrelated == 15000);
    successful_boot(); state = xbuddy_extension::NodeState::unknown;
    const auto missing = clock_ms;
    assert_terminal(); // 9.2 names the missing required node after ten seconds.
    assert(clock_ms - missing == 11000);
    for (int fault : {1, 2}) {
        successful_boot(); error_source = fault;
        assert_failure(); assert_failure(); assert_terminal(); // Modbus failure.
    }
}
'''
        with tempfile.TemporaryDirectory() as directory:
            cpp = pathlib.Path(directory) / "test.cpp"
            binary = pathlib.Path(directory) / "test"
            cpp.write_text(code)
            subprocess.run([
                compiler, "-std=c++20", "-I",
                str(root / "src/common"),
                str(cpp), "-o",
                str(binary)
            ],
                           check=True)
            subprocess.run([str(binary)], check=True, timeout=5)
