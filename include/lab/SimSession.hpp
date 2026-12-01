#pragma once

#include "ma17/EmulatorEvent.hpp"
#include "ma17/EmulatorSnapshot.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace ma17 {
struct EmulatorLoopContext;
}

namespace lab {

enum class ControlType {
    Pedal,
    PedalTarget,
    Load,
    VehicleSpeed,
    Starter,
    Key,
    Pause,
    Resume,
    StepTicks,
    StepIgnition,
    StepInjector,
    StepSpark,
    StepCombustion,
    StepMisfire,
    StepLamp,
    Gear,
    ClutchPressure,
};

struct AppliedControl {
    long long tick = 0;
    ControlType type = ControlType::Pedal;
    double value = 0.0;
};

struct ControlTraceMetadata {
    bool present = false;
    std::uint64_t rom_size = 0;
    std::uint64_t rom_hash = 0;
    std::vector<std::string> scenario_args;
};

bool save_control_trace(const std::string &path,
                        const std::vector<AppliedControl> &controls,
                        const ControlTraceMetadata *metadata = nullptr);
bool load_control_trace(const std::string &path,
                        std::vector<AppliedControl> &controls,
                        ControlTraceMetadata *metadata = nullptr);

struct EventWindow {
    std::size_t base_index = 0;
    std::vector<ma17::EmulatorEvent> events;
};

// Per-reader mirror of the session's event ring, updated with only the
// events appended since the previous update (O(new events) per frame instead
// of copying the whole ring). events() is exactly what copy_event_window()
// would return: the ring contents, oldest first, starting at base_index.
struct EventMirror {
    std::span<const ma17::EmulatorEvent> events() const {
        return {buffer.data() + head, buffer.size() - head};
    }
    std::size_t base_index = 0; // absolute index of events()[0]
    // Internal: buffer[0] has absolute index buffer_base; the window starts
    // at buffer[head]; the prefix [0, head) is dropped in one move once it
    // reaches the ring capacity (amortized O(1) per event).
    std::vector<ma17::EmulatorEvent> buffer;
    std::size_t buffer_base = 0;
    std::size_t head = 0;
    const void *session = nullptr;
};

struct IncrementalEvents {
    std::size_t next_index = 0;
    std::size_t base_index = 0;
    std::vector<ma17::EmulatorEvent> events;
};

class SimSession {
  public:
    explicit SimSession(std::vector<std::string> args,
                        std::size_t event_capacity = 65536,
                        long long capture_tick = 0);
    ~SimSession();
    SimSession(const SimSession &) = delete;
    SimSession &operator=(const SimSession &) = delete;

    void start();
    void stop();
    void set_paused(bool paused);
    bool step_ticks(long long ticks);
    bool step_time(std::chrono::milliseconds duration);
    bool step_until_event(ma17::EmulatorEventType type, long long max_ticks);
    void set_speed(double speed);
    void set_pedal(double pull_m);
    void set_pedal_target(double pull_m);
    void set_load(double torque_nm);
    void set_vehicle_speed(double kmh);
    void set_gear(int gear);
    void set_clutch_pressure(double pressure);
    void set_starter(bool engaged);
    void set_key(bool on);
    void schedule_control(AppliedControl control);
    bool paused() const;
    double speed() const;
    bool latest(ma17::EmulatorSnapshot &snapshot) const;
    std::vector<ma17::EmulatorSnapshot>
    snapshot_window(long long first_tick) const;
    struct SnapshotWindowCache {
        std::vector<ma17::EmulatorSnapshot> samples;
        long long first_tick = 0;
        const SimSession *session = nullptr;
        std::size_t generation = 0;
        // Samples with tick < archived_through_tick are already in archive
        // (decimated extrema) form; raw samples from there up to the session's
        // raw-history front are compacted to the archive in blocks, so the
        // cache stays bounded (~raw history + one block) for any window.
        long long archived_through_tick = 0;
        // Bumped on every change other than an append. stable_prefix is the
        // number of leading samples the latest bump left untouched (valid for
        // readers whose revision is exactly revision - 1).
        std::uint64_t revision = 0;
        std::size_t stable_prefix = 0;
        // Set when the latest bump replaced [stable_prefix, replaced_end) by
        // replaced_count samples that are a tick-ordered subset of them.
        bool replaced_subset = false;
        std::size_t replaced_end = 0;
        std::size_t replaced_count = 0;
        // Compactions shrink the storage by a multiple of this when they can
        // (lab::kScopeChunkSize divides it), so the scope's chunked index keeps
        // the summaries of the samples that only moved.
        static constexpr std::size_t kSpliceAlign = 64;
        std::vector<ma17::EmulatorSnapshot> archive_scratch;
    };
    // The view stays valid until this reader next updates its own cache.
    std::span<const ma17::EmulatorSnapshot>
    snapshot_window(long long first_tick, SnapshotWindowCache &cache) const;
    struct SnapshotRetention {
        std::size_t raw_evicted = 0;
        std::size_t archive_evicted = 0;
    };
    SnapshotRetention snapshot_retention() const;
    bool capture_snapshot(ma17::EmulatorSnapshot &snapshot) const;
    bool finished() const { return finished_.load(); }
    int result() const { return result_.load(); }
    // True once the simulation thread ended on a model exception; the session
    // is then paused and latest() reports `simulation_fault` with the
    // drivetrain channel unavailable. fault_reason() carries the message.
    bool faulted() const { return faulted_.load(); }
    std::string fault_reason() const;
    // Test seam: `hook` runs on the simulation thread at the start of every
    // control batch, so a test can raise a real exception inside the loop.
    // Set it before start(); it is never touched afterwards.
    void set_loop_hook_for_test(std::function<void()> hook) {
        loop_hook_ = std::move(hook);
    }
    std::vector<ma17::EmulatorEvent> events() const;
    EventWindow event_window() const;
    void copy_event_window(EventWindow &window) const;
    void update_event_mirror(EventMirror &mirror) const;
    IncrementalEvents events_since(std::size_t from_index) const;
    std::vector<AppliedControl> control_history() const;
    unsigned long long event_overflow() const;

  private:
    static void receive_snapshot(const ma17::EmulatorSnapshot &snapshot,
                                 void *context);
    static void receive_event(const ma17::EmulatorEvent &event, void *context);
    static void apply_controls(ma17::EmulatorLoopContext &context, void *raw);
    int batch_steps_to_next_control(long long tick, int max_steps) const;
    void record_session_action(ControlType type, double value);
    void flush_session_actions(long long tick);
    void run();

    std::vector<std::string> args_;
    long long stop_tick_ = 0;
    std::thread worker_;
    mutable std::mutex mutex_;
    mutable std::mutex events_mutex_;
    std::condition_variable wake_;
    ma17::EmulatorSnapshot snapshot_{};
    ma17::EmulatorSnapshot capture_snapshot_{};
    std::deque<ma17::EmulatorSnapshot> snapshot_history_;
    void copy_snapshot_window_locked(
        long long first_tick,
        std::vector<ma17::EmulatorSnapshot> &result) const;
    std::vector<ma17::EmulatorSnapshot> copy_snapshot_window_locked(long long first_tick) const;
    std::size_t history_generation_ = 0;
    std::deque<ma17::EmulatorSnapshot> snapshot_archive_;
    std::vector<ma17::EmulatorSnapshot> archive_pending_;
    SnapshotRetention snapshot_retention_{};
    bool has_snapshot_ = false;
    bool has_capture_snapshot_ = false;
    bool paused_ = false;
    bool worker_waiting_ = false;
    long long step_ticks_remaining_ = 0;
    bool step_batch_active_ = false;
    bool step_event_mode_ = false;
    ma17::EmulatorEventType step_event_type_ =
        ma17::EmulatorEventType::IgnitionPin;
    ma17::EmulatorLoopContext *loop_context_ = nullptr;
    int normal_batch_steps_ = 0;
    double speed_ = 1.0;
    double pedal_pull_m_ = 0.0;
    double pedal_target_m_ = 0.0;
    double pedal_applied_m_ = 0.0;
    long long last_pedal_tick_ = -1;
    bool pedal_target_active_ = false;
    double load_torque_nm_ = 0.0;
    bool pedal_override_ = false;
    bool load_override_ = false;
    bool starter_override_ = false;
    bool starter_engaged_ = false;
    long long previous_tick_ = 0;
    std::chrono::steady_clock::time_point pace_deadline_{};
    unsigned long long pace_generation_ = 0;
    std::deque<AppliedControl> pending_controls_;
    std::vector<AppliedControl> pending_session_actions_;
    std::vector<AppliedControl> control_history_;
    const std::size_t event_capacity_;
    const long long capture_tick_;
    std::vector<ma17::EmulatorEvent> events_;
    std::size_t event_head_ = 0;
    std::size_t event_base_index_ = 0;
    unsigned long long event_overflow_ = 0;
    std::atomic<bool> cancel_{false};
    std::atomic<bool> finished_{false};
    std::atomic<int> result_{0};
    std::atomic<bool> faulted_{false};
    std::string fault_reason_; // guarded by mutex_
    void record_fault(const char *reason);
    std::function<void()> loop_hook_;
};

} // namespace lab
