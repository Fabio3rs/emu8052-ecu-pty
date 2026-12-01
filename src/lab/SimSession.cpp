#include "engine/ControlLimits.hpp"
#include "lab/SimSession.hpp"

#include <cstdio>

#include "engine/Drivetrain.hpp"
#include "engine/ThrottleAssembly.hpp"
#include "lab/AcousticAdapter.hpp"
#include "ma17/EmulatorLoop.hpp"
#include "ma17/Runner.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace lab {
namespace {

void append_archive_extrema(const std::vector<ma17::EmulatorSnapshot> &pending,
                            std::deque<ma17::EmulatorSnapshot> &archive) {
    if (pending.empty())
        return;
    std::vector<bool> keep(pending.size(), false);
    keep.front() = true;
    keep.back() = true;
    struct Field {
        double ma17::EmulatorSnapshot::*value;
        bool ma17::EmulatorSnapshot::*available;
        bool requires_exhaust_sample = false;
    };
    constexpr std::array<Field, 20> fields{
        {{&ma17::EmulatorSnapshot::vehicle_speed_kmh,
          &ma17::EmulatorSnapshot::vehicle_speed_available},
         {&ma17::EmulatorSnapshot::clutch_pressure,
          &ma17::EmulatorSnapshot::drivetrain_available},
         {&ma17::EmulatorSnapshot::clutch_crank_torque_nm,
          &ma17::EmulatorSnapshot::drivetrain_available},
         {&ma17::EmulatorSnapshot::clutch_heat_j,
          &ma17::EmulatorSnapshot::drivetrain_available},
         {&ma17::EmulatorSnapshot::rpm,
          &ma17::EmulatorSnapshot::crank_available},
         {&ma17::EmulatorSnapshot::applied_load_nm,
          &ma17::EmulatorSnapshot::crank_available},
         {&ma17::EmulatorSnapshot::lambda,
          &ma17::EmulatorSnapshot::crank_available, true},
         {&ma17::EmulatorSnapshot::lambda_voltage_v,
          &ma17::EmulatorSnapshot::crank_available},
         {&ma17::EmulatorSnapshot::battery_supply_v,
          &ma17::EmulatorSnapshot::battery_supply_available},
         {&ma17::EmulatorSnapshot::tps_track1_v,
          &ma17::EmulatorSnapshot::tps_available},
         {&ma17::EmulatorSnapshot::tps_track2_v,
          &ma17::EmulatorSnapshot::tps_available},
         {&ma17::EmulatorSnapshot::throttle_angle_rad,
          &ma17::EmulatorSnapshot::throttle_available},
         {&ma17::EmulatorSnapshot::coolant_c,
          &ma17::EmulatorSnapshot::thermal_available},
         {&ma17::EmulatorSnapshot::intake_air_c,
          &ma17::EmulatorSnapshot::thermal_available},
         {&ma17::EmulatorSnapshot::thermostat_open_fraction,
          &ma17::EmulatorSnapshot::thermal_available},
         {&ma17::EmulatorSnapshot::manifold_pressure_pa,
          &ma17::EmulatorSnapshot::intake_available},
         {&ma17::EmulatorSnapshot::air_in_kg_s,
          &ma17::EmulatorSnapshot::intake_available},
         {&ma17::EmulatorSnapshot::fuel_film_kg,
          &ma17::EmulatorSnapshot::intake_available},
         {&ma17::EmulatorSnapshot::fuel_vapor_kg,
          &ma17::EmulatorSnapshot::intake_available},
         {&ma17::EmulatorSnapshot::idle_stem_m,
          &ma17::EmulatorSnapshot::idle_bridge_candidate}}};
    constexpr std::array<std::size_t, 6> adc_channels{0, 1, 2, 3, 5, 6};
    const auto valid_field = [](const ma17::EmulatorSnapshot &sample,
                                const Field &field) {
        return sample.*field.available &&
               (!field.requires_exhaust_sample ||
                sample.exhaust_sample_available) &&
               std::isfinite(sample.*field.value);
    };
    const auto valid_adc = [](const ma17::EmulatorSnapshot &sample,
                              std::size_t channel) {
        const auto &adc = sample.adc_last_conversion[channel];
        return adc.sampled && adc.voltage_available &&
               adc.tick <= static_cast<std::uint64_t>(sample.tick) &&
               static_cast<std::uint64_t>(sample.tick) - adc.tick <= 99000 &&
               std::isfinite(adc.pin_voltage_v);
    };
    for (const auto field : fields) {
        std::size_t minimum = pending.size();
        std::size_t maximum = pending.size();
        for (std::size_t index = 0; index < pending.size(); ++index) {
            const double value = pending[index].*field.value;
            if (!valid_field(pending[index], field))
                continue;
            if (minimum == pending.size() ||
                value < pending[minimum].*field.value)
                minimum = index;
            if (maximum == pending.size() ||
                value > pending[maximum].*field.value)
                maximum = index;
        }
        if (minimum != pending.size()) {
            keep[minimum] = true;
            keep[maximum] = true;
        }
    }
    for (const std::size_t channel : adc_channels) {
        std::size_t minimum = pending.size();
        std::size_t maximum = pending.size();
        for (std::size_t index = 0; index < pending.size(); ++index) {
            if (!valid_adc(pending[index], channel))
                continue;
            const double value =
                pending[index].adc_last_conversion[channel].pin_voltage_v;
            if (minimum == pending.size() ||
                value <
                    pending[minimum].adc_last_conversion[channel].pin_voltage_v)
                minimum = index;
            if (maximum == pending.size() ||
                value >
                    pending[maximum].adc_last_conversion[channel].pin_voltage_v)
                maximum = index;
        }
        if (minimum != pending.size()) {
            keep[minimum] = true;
            keep[maximum] = true;
        }
    }
    for (std::size_t index = 1; index < pending.size(); ++index) {
        for (const auto field : fields) {
            const bool before_valid = valid_field(pending[index - 1], field);
            const bool after_valid = valid_field(pending[index], field);
            if (before_valid != after_valid) {
                keep[index - 1] = true;
                keep[index] = true;
            }
        }
        if (pending[index - 1].exhaust_sample_available !=
            pending[index].exhaust_sample_available) {
            keep[index - 1] = true;
            keep[index] = true;
        }
        if (pending[index].idle_contact_closed !=
                pending[index - 1].idle_contact_closed ||
            pending[index].radiator_fan_on !=
                pending[index - 1].radiator_fan_on) {
            keep[index - 1] = true;
            keep[index] = true;
        }
        if (pending[index].drivetrain_available !=
                pending[index - 1].drivetrain_available ||
            (pending[index].drivetrain_available &&
             pending[index].transmission_gear !=
                 pending[index - 1].transmission_gear)) {
            keep[index - 1] = true;
            keep[index] = true;
        }
        for (const std::size_t channel : adc_channels) {
            const auto &before =
                pending[index - 1].adc_last_conversion[channel];
            const auto &after = pending[index].adc_last_conversion[channel];
            if (valid_adc(pending[index - 1], channel) !=
                valid_adc(pending[index], channel)) {
                keep[index - 1] = true;
                keep[index] = true;
            }
            if (valid_adc(pending[index - 1], channel) &&
                valid_adc(pending[index], channel) &&
                std::abs(after.pin_voltage_v - before.pin_voltage_v) > 0.25) {
                keep[index - 1] = true;
                keep[index] = true;
            }
        }
    }
    for (std::size_t index = 0; index < pending.size(); ++index) {
        if (keep[index])
            archive.push_back(pending[index]);
    }
}

const char *control_name(ControlType type) {
    switch (type) {
    case ControlType::Pedal:
        return "pedal";
    case ControlType::PedalTarget:
        return "pedal_target";
    case ControlType::Load:
        return "load";
    case ControlType::VehicleSpeed:
        return "vehicle_speed";
    case ControlType::Gear:
        return "gear";
    case ControlType::ClutchPressure:
        return "clutch_pressure";
    case ControlType::Starter:
        return "starter";
    case ControlType::Key:
        return "key";
    case ControlType::Pause:
        return "pause";
    case ControlType::Resume:
        return "resume";
    case ControlType::StepTicks:
        return "step_ticks";
    case ControlType::StepIgnition:
        return "step_ignition";
    case ControlType::StepInjector:
        return "step_injector";
    case ControlType::StepSpark:
        return "step_spark";
    case ControlType::StepCombustion:
        return "step_combustion";
    case ControlType::StepMisfire:
        return "step_misfire";
    case ControlType::StepLamp:
        return "step_lamp";
    }
    return nullptr;
}

bool parse_control_name(const std::string &name, ControlType &type) {
    for (ControlType candidate :
         {ControlType::Pedal, ControlType::PedalTarget, ControlType::Load,
          ControlType::VehicleSpeed, ControlType::Starter, ControlType::Key,
          ControlType::Pause, ControlType::Resume, ControlType::StepTicks,
          ControlType::StepIgnition, ControlType::StepInjector,
          ControlType::StepSpark, ControlType::StepCombustion,
          ControlType::StepMisfire, ControlType::StepLamp, ControlType::Gear,
          ControlType::ClutchPressure}) {
        if (name == control_name(candidate)) {
            type = candidate;
            return true;
        }
    }
    return false;
}

bool valid_control(const AppliedControl &control) {
    if (control.tick < 0 || !std::isfinite(control.value) ||
        !control_name(control.type))
        return false;
    switch (control.type) {
    case ControlType::Pedal:
    case ControlType::PedalTarget:
        return control.value >= 0.0 && control.value <= engine::max_pedal_pull_m();
    case ControlType::Load:
        return control.value >= 0.0 && control.value <= engine::max_brake_nm();
    case ControlType::VehicleSpeed:
        return control.value >= 0.0 && control.value <= 200.0;
    case ControlType::Gear:
        return control.value >= -1.0 && control.value <= 5.0 &&
               std::trunc(control.value) == control.value;
    case ControlType::ClutchPressure:
        return control.value >= 0.0 && control.value <= 1.0;
    case ControlType::Starter:
    case ControlType::Key:
        return control.value == 0.0 || control.value == 1.0;
    case ControlType::Pause:
    case ControlType::Resume:
        return control.value == 0.0;
    case ControlType::StepTicks:
    case ControlType::StepIgnition:
    case ControlType::StepInjector:
    case ControlType::StepSpark:
    case ControlType::StepCombustion:
    case ControlType::StepMisfire:
    case ControlType::StepLamp:
        return control.value >= 1.0 && control.value <= 9007199254740991.0 &&
               std::trunc(control.value) == control.value;
    }
    return false;
}

} // namespace

bool save_control_trace(const std::string &path,
                        const std::vector<AppliedControl> &controls,
                        const ControlTraceMetadata *metadata) {
    if (!std::all_of(controls.begin(), controls.end(), valid_control))
        return false;
    if (metadata && metadata->present &&
        (metadata->scenario_args.size() > 128 ||
         std::any_of(metadata->scenario_args.begin(),
                     metadata->scenario_args.end(), [](const auto &arg) {
                         return arg.empty() || arg.size() > 4096 ||
                                arg.find_first_of("\r\n") != std::string::npos;
                     })))
        return false;
    std::ofstream out(path);
    if (!out)
        return false;
    if (metadata && metadata->present) {
        out << "sevel-ma17-controls-v2\nrom " << metadata->rom_size << ' '
            << std::hex << metadata->rom_hash << std::dec << "\nargs "
            << metadata->scenario_args.size() << '\n';
        for (const auto &arg : metadata->scenario_args)
            out << "arg " << std::quoted(arg) << '\n';
        out << "controls\n";
    } else {
        out << "sevel-ma17-controls-v1\n";
    }
    out << std::setprecision(17);
    for (const auto &control : controls) {
        out << control.tick << ' ' << control_name(control.type) << ' '
            << control.value << '\n';
    }
    return static_cast<bool>(out);
}

bool load_control_trace(const std::string &path,
                        std::vector<AppliedControl> &controls,
                        ControlTraceMetadata *metadata) {
    std::ifstream in(path);
    std::string line;
    if (!std::getline(in, line))
        return false;
    ControlTraceMetadata parsed_metadata;
    if (line == "sevel-ma17-controls-v2") {
        parsed_metadata.present = true;
        if (!std::getline(in, line))
            return false;
        std::istringstream rom(line);
        std::string tag;
        if (!(rom >> tag >> parsed_metadata.rom_size) || tag != "rom" ||
            !(rom >> std::hex >> parsed_metadata.rom_hash) ||
            !(rom >> std::ws).eof())
            return false;
        if (!std::getline(in, line))
            return false;
        std::istringstream count_row(line);
        std::size_t count = 0;
        if (!(count_row >> tag >> count) || tag != "args" || count > 128 ||
            !(count_row >> std::ws).eof())
            return false;
        parsed_metadata.scenario_args.reserve(count);
        for (std::size_t index = 0; index < count; ++index) {
            if (!std::getline(in, line))
                return false;
            std::istringstream arg_row(line);
            std::string arg;
            if (!(arg_row >> tag) || tag != "arg" ||
                (arg_row >> std::ws).peek() != '"' ||
                !(arg_row >> std::quoted(arg)) || arg.empty() ||
                arg.size() > 4096 || !(arg_row >> std::ws).eof())
                return false;
            parsed_metadata.scenario_args.push_back(std::move(arg));
        }
        if (!std::getline(in, line) || line != "controls")
            return false;
    } else if (line != "sevel-ma17-controls-v1") {
        return false;
    }
    std::vector<AppliedControl> parsed;
    parsed.reserve(256);
    while (std::getline(in, line)) {
        AppliedControl control;
        std::string type;
        std::istringstream row(line);
        if (!(row >> control.tick >> type >> control.value) ||
            !parse_control_name(type, control.type) || !valid_control(control))
            return false;
        row >> std::ws;
        if (!row.eof())
            return false;
        parsed.push_back(control);
    }
    if (!in.eof())
        return false;
    controls = std::move(parsed);
    if (metadata)
        *metadata = std::move(parsed_metadata);
    return true;
}

SimSession::SimSession(std::vector<std::string> args,
                       std::size_t event_capacity, long long capture_tick)
    : args_(std::move(args)), event_capacity_(event_capacity),
      capture_tick_(capture_tick) {
    if (event_capacity_ == 0)
        throw std::invalid_argument("event capacity must be positive");
    pending_session_actions_.reserve(16);
    control_history_.reserve(4096);
    events_.reserve(event_capacity_);
    for (std::size_t index = 0; index + 1 < args_.size(); ++index) {
        if (args_[index] != "--stop-ticks")
            continue;
        const auto &text = args_[index + 1];
        long long parsed = 0;
        const auto [end, error] =
            std::from_chars(text.data(), text.data() + text.size(), parsed);
        if (error == std::errc{} && end == text.data() + text.size() &&
            parsed > 0)
            stop_tick_ = parsed;
    }
}

SimSession::~SimSession() { stop(); }

void SimSession::start() {
    if (worker_.joinable() || cancel_.load() || finished_.load())
        throw std::logic_error("simulation session already started or stopped");
    worker_ = std::thread(&SimSession::run, this);
}

void SimSession::stop() {
    cancel_.store(true);
    wake_.notify_all();
    if (worker_.joinable())
        worker_.join();
}

void SimSession::set_paused(bool paused) {
    std::lock_guard lock(mutex_);
    if (paused_ != paused) {
        record_session_action(paused ? ControlType::Pause : ControlType::Resume,
                              0.0);
        ++pace_generation_;
        if (!paused) {
            pace_deadline_ = std::chrono::steady_clock::now();
            step_ticks_remaining_ = 0;
            step_event_mode_ = false;
        }
    }
    paused_ = paused;
    wake_.notify_all();
}

bool SimSession::step_ticks(long long ticks) {
    std::lock_guard lock(mutex_);
    if (!paused_ || step_event_mode_ || finished_.load() || cancel_.load() ||
        ticks <= 0 || ticks > 9007199254740991LL ||
        ticks > std::numeric_limits<long long>::max() - step_ticks_remaining_)
        return false;
    record_session_action(ControlType::StepTicks, static_cast<double>(ticks));
    step_ticks_remaining_ += ticks;
    wake_.notify_all();
    return true;
}

bool SimSession::step_time(std::chrono::milliseconds duration) {
    static_assert(emulator_ticks_per_second % 1000 == 0);
    constexpr long long ticks_per_millisecond =
        emulator_ticks_per_second / 1000;
    if (duration.count() <= 0 ||
        duration.count() >
            std::numeric_limits<long long>::max() / ticks_per_millisecond)
        return false;
    return step_ticks(duration.count() * ticks_per_millisecond);
}

bool SimSession::step_until_event(ma17::EmulatorEventType type,
                                  long long max_ticks) {
    std::lock_guard lock(mutex_);
    if (!paused_ || finished_.load() || cancel_.load() || max_ticks <= 0 ||
        max_ticks > 9007199254740991LL || step_ticks_remaining_ != 0 ||
        step_batch_active_)
        return false;
    ControlType control_type;
    switch (type) {
    case ma17::EmulatorEventType::IgnitionPin:
        control_type = ControlType::StepIgnition;
        break;
    case ma17::EmulatorEventType::InjectorPin:
        control_type = ControlType::StepInjector;
        break;
    case ma17::EmulatorEventType::Spark:
        control_type = ControlType::StepSpark;
        break;
    case ma17::EmulatorEventType::Combustion:
        control_type = ControlType::StepCombustion;
        break;
    case ma17::EmulatorEventType::Misfire:
        control_type = ControlType::StepMisfire;
        break;
    case ma17::EmulatorEventType::LampCandidate:
        control_type = ControlType::StepLamp;
        break;
    default:
        return false;
    }
    record_session_action(control_type, static_cast<double>(max_ticks));
    step_ticks_remaining_ = max_ticks;
    step_event_type_ = type;
    step_event_mode_ = true;
    wake_.notify_all();
    return true;
}

void SimSession::set_speed(double speed) {
    std::lock_guard lock(mutex_);
    const double adjusted = std::clamp(speed, 0.1, 16.0);
    if (speed_ != adjusted) {
        speed_ = adjusted;
        pace_deadline_ = std::chrono::steady_clock::now();
        ++pace_generation_;
    }
    wake_.notify_all();
}

void SimSession::set_pedal(double pull_m) {
    schedule_control({0, ControlType::Pedal, std::clamp(pull_m, 0.0, engine::max_pedal_pull_m())});
}

void SimSession::set_pedal_target(double pull_m) {
    schedule_control({0, ControlType::PedalTarget,
                      std::clamp(pull_m, 0.0, engine::max_pedal_pull_m())});
}

void SimSession::set_load(double torque_nm) {
    schedule_control({0, ControlType::Load, std::clamp(torque_nm, 0.0, engine::max_brake_nm())});
}

void SimSession::set_vehicle_speed(double kmh) {
    schedule_control(
        {0, ControlType::VehicleSpeed, std::clamp(kmh, 0.0, 200.0)});
}

void SimSession::set_starter(bool engaged) {
    schedule_control({0, ControlType::Starter, engaged ? 1.0 : 0.0});
}

void SimSession::set_gear(int gear) {
    schedule_control({0, ControlType::Gear, static_cast<double>(gear)});
}

void SimSession::set_clutch_pressure(double pressure) {
    schedule_control({0, ControlType::ClutchPressure, pressure});
}

void SimSession::set_key(bool on) {
    schedule_control({0, ControlType::Key, on ? 1.0 : 0.0});
}

void SimSession::schedule_control(AppliedControl control) {
    if (!valid_control(control))
        throw std::invalid_argument("invalid scheduled control");
    std::lock_guard lock(mutex_);
    const auto position = std::upper_bound(
        pending_controls_.begin(), pending_controls_.end(), control.tick,
        [](long long tick, const AppliedControl &queued) {
            return tick < queued.tick;
        });
    pending_controls_.insert(position, control);
}

bool SimSession::paused() const {
    std::lock_guard lock(mutex_);
    return paused_;
}

double SimSession::speed() const {
    std::lock_guard lock(mutex_);
    return speed_;
}

bool SimSession::latest(ma17::EmulatorSnapshot &snapshot) const {
    std::lock_guard lock(mutex_);
    if (!has_snapshot_)
        return false;
    snapshot = snapshot_;
    if (faulted_.load()) {
        snapshot.simulation_fault = true;
        snapshot.drivetrain_available = false;
    }
    return true;
}

std::vector<ma17::EmulatorSnapshot>
SimSession::snapshot_window(long long first_tick) const {
    std::lock_guard lock(mutex_);
    return copy_snapshot_window_locked(first_tick);
}

void SimSession::copy_snapshot_window_locked(
    long long first_tick,
    std::vector<ma17::EmulatorSnapshot> &result) const {
    result.clear();
    auto archive_first = snapshot_archive_.end();
    auto archive_end = snapshot_archive_.end();
    if (!snapshot_archive_.empty() && !snapshot_history_.empty()) {
        archive_first = std::lower_bound(
            snapshot_archive_.begin(), snapshot_archive_.end(), first_tick,
            [](const auto &sample, long long tick) {
                return sample.tick < tick;
            });
        archive_end =
            std::lower_bound(archive_first, snapshot_archive_.end(),
                             snapshot_history_.front().tick,
                             [](const auto &sample, long long tick) {
                                 return sample.tick < tick;
                             });
    }
    const auto first = std::lower_bound(
        snapshot_history_.begin(), snapshot_history_.end(), first_tick,
        [](const ma17::EmulatorSnapshot &sample, long long tick) {
            return sample.tick < tick;
        });
    const std::size_t archive_count =
        static_cast<std::size_t>(archive_end - archive_first);
    const std::size_t history_count =
        static_cast<std::size_t>(snapshot_history_.end() - first);
    result.reserve(archive_count + history_count);
    if (archive_count > 0)
        result.insert(result.end(), archive_first, archive_end);
    if (history_count > 0)
        result.insert(result.end(), first, snapshot_history_.end());
}

std::vector<ma17::EmulatorSnapshot>
SimSession::copy_snapshot_window_locked(long long first_tick) const {
    std::vector<ma17::EmulatorSnapshot> result;
    copy_snapshot_window_locked(first_tick, result);
    return result;
}

std::span<const ma17::EmulatorSnapshot>
SimSession::snapshot_window(long long first_tick, SnapshotWindowCache &cache) const {
    // Raw samples older than the raw history are compacted to their archive
    // form once this many accumulate (~4 s at 2 kHz), bounding the cache to
    // about raw history (16384) + this block + the archived prefix.
    constexpr std::ptrdiff_t kCompactBlock = 8192;
    const auto tick_less = [](const auto &s, long long tick) {
        return s.tick < tick;
    };
    const auto bump = [&cache](std::size_t stable_prefix) {
        ++cache.revision;
        cache.stable_prefix = stable_prefix;
        cache.replaced_subset = false;
    };
    auto &samples = cache.samples;
    std::ptrdiff_t compact_begin = 0;
    std::ptrdiff_t compact_end = 0;
    {
        std::lock_guard lock(mutex_);
        const bool behind_raw_history =
            !samples.empty() && !snapshot_history_.empty() &&
            samples.back().tick < snapshot_history_.front().tick;
        if (cache.session != this || cache.generation != history_generation_ ||
            first_tick < cache.first_tick || samples.empty() ||
            behind_raw_history) {
            copy_snapshot_window_locked(first_tick, samples);
            cache.session = this;
            cache.generation = history_generation_;
            cache.archived_through_tick =
                snapshot_history_.empty() ? std::numeric_limits<long long>::min()
                                          : snapshot_history_.front().tick;
            bump(0);
        } else if (!snapshot_history_.empty()) {
            const auto next = std::upper_bound(
                snapshot_history_.begin(), snapshot_history_.end(),
                samples.back().tick,
                [](long long tick, const auto &s) { return tick < s.tick; });
            if (next != snapshot_history_.end())
                samples.insert(samples.end(), next, snapshot_history_.end());
            // Archive buckets are final only once flushed from pending.
            long long archive_limit = snapshot_history_.front().tick;
            if (!archive_pending_.empty())
                archive_limit =
                    std::min(archive_limit, archive_pending_.front().tick);
            if (archive_limit > cache.archived_through_tick) {
                compact_begin =
                    std::lower_bound(samples.begin(), samples.end(),
                                     cache.archived_through_tick, tick_less) -
                    samples.begin();
                compact_end = std::lower_bound(samples.begin() + compact_begin,
                                               samples.end(), archive_limit,
                                               tick_less) -
                              samples.begin();
                if (compact_end - compact_begin > kCompactBlock) {
                    // Only the (few) archive entries are copied under the lock.
                    const auto from = std::lower_bound(
                        snapshot_archive_.begin(), snapshot_archive_.end(),
                        samples[static_cast<std::size_t>(compact_begin)].tick,
                        tick_less);
                    auto to = std::lower_bound(
                        from, snapshot_archive_.end(), archive_limit, tick_less);
                    // Leave up to a few dozen raw samples for the next block
                    // so the block shrinks by a multiple of kSpliceAlign: the
                    // scope index then shifts the tail's summaries instead of
                    // recomputing them.
                    constexpr std::ptrdiff_t kAlign =
                        SnapshotWindowCache::kSpliceAlign;
                    std::ptrdiff_t end = compact_end;
                    auto end_to = to;
                    const auto removed = [&] {
                        return (end - compact_begin) - (end_to - from);
                    };
                    while (removed() > 0 && removed() % kAlign != 0 &&
                           compact_end - end < 4 * kAlign) {
                        --end;
                        const long long tick =
                            samples[static_cast<std::size_t>(end)].tick;
                        while (end_to != from && std::prev(end_to)->tick >= tick)
                            --end_to;
                    }
                    if (end < compact_end && removed() > 0 &&
                        removed() % kAlign == 0) {
                        archive_limit = samples[static_cast<std::size_t>(end)].tick;
                        compact_end = end;
                        to = end_to;
                    }
                    cache.archive_scratch.assign(from, to);
                    cache.archived_through_tick = archive_limit;
                } else {
                    compact_begin = compact_end = 0;
                }
            }
        }
    }
    cache.first_tick = first_tick;
    if (compact_end > compact_begin) {
        // Outside the lock: replace the raw block by its archive extrema. The
        // archive entries are a subset of these raw samples, so the block only
        // shrinks and the result equals snapshot_window(first_tick) up to the
        // raw history front.
        const auto &archived = cache.archive_scratch;
        const auto block = compact_end - compact_begin;
        const bool subset =
            static_cast<std::ptrdiff_t>(archived.size()) <= block;
        if (subset) {
            const auto out = std::copy(archived.begin(), archived.end(),
                                       samples.begin() + compact_begin);
            samples.erase(out, samples.begin() + compact_end);
        } else {
            samples.erase(samples.begin() + compact_begin,
                          samples.begin() + compact_end);
            samples.insert(samples.begin() + compact_begin, archived.begin(),
                           archived.end());
        }
        bump(static_cast<std::size_t>(compact_begin));
        cache.replaced_subset = subset;
        cache.replaced_end = static_cast<std::size_t>(compact_end);
        cache.replaced_count = archived.size();
    }
    const auto first =
        std::lower_bound(samples.begin(), samples.end(), first_tick, tick_less);
    // Compact occasionally so advancing a scope by one sample doesn't move its entire history.
    if (first - samples.begin() > samples.end() - first) {
        samples.erase(samples.begin(), first);
        bump(0);
        return samples;
    }
    return {first, samples.end()};
}

SimSession::SnapshotRetention SimSession::snapshot_retention() const {
    std::lock_guard lock(mutex_);
    return snapshot_retention_;
}

bool SimSession::capture_snapshot(ma17::EmulatorSnapshot &snapshot) const {
    std::lock_guard lock(mutex_);
    if (!has_capture_snapshot_)
        return false;
    snapshot = capture_snapshot_;
    return true;
}

std::vector<ma17::EmulatorEvent> SimSession::events() const {
    return event_window().events;
}

void SimSession::copy_event_window(EventWindow &window) const {
    std::lock_guard lock(events_mutex_);
    window.base_index = event_base_index_;
    window.events.clear();
    window.events.reserve(events_.size());
    const auto head =
        events_.begin() + static_cast<std::ptrdiff_t>(event_head_);
    window.events.insert(window.events.end(), head, events_.end());
    window.events.insert(window.events.end(), events_.begin(), head);
}

void SimSession::update_event_mirror(EventMirror &mirror) const {
    auto &buffer = mirror.buffer;
    {
        std::lock_guard lock(events_mutex_);
        const std::size_t ring = events_.size();
        const std::size_t available_end = event_base_index_ + ring;
        const std::size_t mirrored_end = mirror.buffer_base + buffer.size();
        const auto ring_at = [&](std::size_t absolute) -> const auto & {
            return events_[(event_head_ + (absolute - event_base_index_)) % ring];
        };
        if (mirror.session != this || mirrored_end < event_base_index_ ||
            mirrored_end > available_end) {
            // First use or fell behind the ring: copy the whole window once.
            if (buffer.capacity() < 2 * event_capacity_)
                buffer.reserve(2 * event_capacity_);
            buffer.clear();
            const auto head =
                events_.begin() + static_cast<std::ptrdiff_t>(event_head_);
            buffer.insert(buffer.end(), head, events_.end());
            buffer.insert(buffer.end(), events_.begin(), head);
            mirror.buffer_base = event_base_index_;
            mirror.session = this;
        } else {
            for (std::size_t index = mirrored_end; index < available_end;
                 ++index)
                buffer.push_back(ring_at(index));
        }
        mirror.base_index = event_base_index_;
    }
    mirror.head = mirror.base_index - mirror.buffer_base;
    if (mirror.head >= event_capacity_) {
        buffer.erase(buffer.begin(),
                     buffer.begin() + static_cast<std::ptrdiff_t>(mirror.head));
        mirror.buffer_base += mirror.head;
        mirror.head = 0;
    }
}

EventWindow SimSession::event_window() const {
    EventWindow window;
    copy_event_window(window);
    return window;
}

IncrementalEvents SimSession::events_since(std::size_t from_index) const {
    std::lock_guard lock(events_mutex_);
    IncrementalEvents result;
    result.base_index = event_base_index_;
    if (events_.empty()) {
        result.next_index = event_base_index_;
        return result;
    }
    const std::size_t count_available = event_base_index_ + events_.size();
    const std::size_t start_idx = std::max(from_index, event_base_index_);
    result.next_index = count_available;
    if (start_idx >= count_available)
        return result;
    const std::size_t num_events = count_available - start_idx;
    result.events.reserve(num_events);
    for (std::size_t k = start_idx; k < count_available; ++k) {
        const std::size_t ring_idx =
            (event_head_ + (k - event_base_index_)) % events_.size();
        result.events.push_back(events_[ring_idx]);
    }
    return result;
}

std::vector<AppliedControl> SimSession::control_history() const {
    std::lock_guard lock(mutex_);
    return control_history_;
}

unsigned long long SimSession::event_overflow() const {
    std::lock_guard lock(events_mutex_);
    return event_overflow_;
}

int SimSession::batch_steps_to_next_control(long long tick,
                                            int max_steps) const {
    long long steps = max_steps;
    if (!pending_controls_.empty() && pending_controls_.front().tick > tick)
        steps = std::min(steps, pending_controls_.front().tick - tick);
    if (!has_capture_snapshot_ && capture_tick_ > tick)
        steps = std::min(steps, capture_tick_ - tick);
    return static_cast<int>(steps);
}

void SimSession::record_session_action(ControlType type, double value) {
    if (worker_waiting_ && loop_context_)
        control_history_.push_back({loop_context_->ticks, type, value});
    else
        pending_session_actions_.push_back({0, type, value});
}

void SimSession::flush_session_actions(long long tick) {
    for (auto action : pending_session_actions_) {
        action.tick = tick;
        control_history_.push_back(action);
    }
    pending_session_actions_.clear();
}

void SimSession::receive_snapshot(const ma17::EmulatorSnapshot &snapshot,
                                  void *context) {
    auto &self = *static_cast<SimSession *>(context);
    std::unique_lock lock(self.mutex_);
    self.snapshot_ = snapshot;
    self.has_snapshot_ = true;
    if (!self.snapshot_history_.empty() &&
        snapshot.tick < self.snapshot_history_.back().tick) {
        self.snapshot_history_.clear();
        ++self.history_generation_;
        self.snapshot_archive_.clear();
        self.archive_pending_.clear();
        self.snapshot_retention_ = {};
    }
    if (self.snapshot_history_.empty() ||
        snapshot.tick > self.snapshot_history_.back().tick) {
        self.snapshot_history_.push_back(snapshot);
        constexpr std::size_t max_samples = 16384;
        if (self.snapshot_history_.size() > max_samples) {
            self.snapshot_history_.pop_front();
            ++self.snapshot_retention_.raw_evicted;
        }
        constexpr long long archive_step_ticks = 99000; // 100 ms simulated.
        if (!self.archive_pending_.empty() &&
            snapshot.tick - self.archive_pending_.front().tick >=
                archive_step_ticks) {
            append_archive_extrema(self.archive_pending_,
                                   self.snapshot_archive_);
            self.archive_pending_.clear();
        }
        self.archive_pending_.push_back(snapshot);
        constexpr long long archive_span_ticks = 300LL * 990000;
        while (!self.snapshot_archive_.empty() &&
               self.snapshot_archive_.front().tick <
                   snapshot.tick - archive_span_ticks) {
            self.snapshot_archive_.pop_front();
            ++self.snapshot_retention_.archive_evicted;
        }
    }
    if (!self.has_capture_snapshot_ && self.capture_tick_ > 0 &&
        snapshot.tick >= self.capture_tick_) {
        self.capture_snapshot_ = snapshot;
        self.has_capture_snapshot_ = true;
    }
    self.wake_.notify_all();
    const bool first = self.previous_tick_ == 0;
    const long long elapsed = snapshot.tick - self.previous_tick_;
    self.previous_tick_ = snapshot.tick;
    if (self.step_batch_active_) {
        self.step_ticks_remaining_ -=
            std::min(self.step_ticks_remaining_, elapsed);
        self.step_batch_active_ = false;
        if (self.step_ticks_remaining_ == 0)
            self.step_event_mode_ = false;
    }
    const auto next_step = [&self] {
        if (self.step_ticks_remaining_ <= 0)
            return false;
        const int requested = static_cast<int>(
            std::min(self.step_ticks_remaining_,
                     static_cast<long long>(self.normal_batch_steps_)));
        self.loop_context_->steps_per_batch =
            self.batch_steps_to_next_control(self.snapshot_.tick, requested);
        self.step_batch_active_ = true;
        return true;
    };
    self.flush_session_actions(snapshot.tick);
    if (self.stop_tick_ > 0 && snapshot.tick >= self.stop_tick_)
        return;
    while (self.paused_ && !self.cancel_.load()) {
        if (next_step()) {
            self.worker_waiting_ = false;
            return;
        }
        self.worker_waiting_ = true;
        self.wake_.wait(lock);
    }
    self.worker_waiting_ = false;
    if (self.cancel_.load())
        return;
    self.loop_context_->steps_per_batch = self.batch_steps_to_next_control(
        self.snapshot_.tick, self.normal_batch_steps_);
    const auto now = std::chrono::steady_clock::now();
    if (first)
        self.pace_deadline_ = now;
    self.pace_deadline_ +=
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(
                static_cast<double>(elapsed) /
                (emulator_ticks_per_second * self.speed_)));
    if (self.pace_deadline_ + std::chrono::milliseconds(100) < now)
        self.pace_deadline_ = now;
    const auto generation = self.pace_generation_;
    if (self.pace_deadline_ > now + std::chrono::milliseconds(2))
        self.wake_.wait_until(lock, self.pace_deadline_, [&self, generation] {
            return self.cancel_.load() || self.paused_ ||
                   self.pace_generation_ != generation;
        });
    self.flush_session_actions(snapshot.tick);
    while (self.paused_ && !self.cancel_.load()) {
        if (next_step()) {
            self.worker_waiting_ = false;
            return;
        }
        self.worker_waiting_ = true;
        self.wake_.wait(lock);
    }
    self.worker_waiting_ = false;
    self.loop_context_->steps_per_batch = self.batch_steps_to_next_control(
        self.snapshot_.tick, self.normal_batch_steps_);
}

void SimSession::receive_event(const ma17::EmulatorEvent &event,
                               void *context) {
    auto &self = *static_cast<SimSession *>(context);
    {
        std::lock_guard lock(self.events_mutex_);
        if (self.events_.size() == self.event_capacity_) {
            self.events_[self.event_head_] = event;
            self.event_head_ = (self.event_head_ + 1) % self.event_capacity_;
            ++self.event_base_index_;
            ++self.event_overflow_;
        } else {
            self.events_.push_back(event);
        }
    }
    if (self.step_event_mode_ && self.step_batch_active_ &&
        event.type == self.step_event_type_) {
        std::lock_guard lock(self.mutex_);
        const long long consumed = event.tick - self.previous_tick_;
        if (consumed > 0 && consumed <= self.loop_context_->steps_per_batch) {
            self.loop_context_->steps_per_batch = static_cast<int>(consumed);
            self.step_ticks_remaining_ =
                std::min(self.step_ticks_remaining_, consumed);
        }
    }
}

void SimSession::apply_controls(ma17::EmulatorLoopContext &context, void *raw) {
    auto &self = *static_cast<SimSession *>(raw);
    if (self.loop_hook_)
        self.loop_hook_();
    std::unique_lock lock(self.mutex_);
    if (!self.loop_context_) {
        self.loop_context_ = &context;
        self.normal_batch_steps_ = context.steps_per_batch;
    }
    const auto ready = std::upper_bound(
        self.pending_controls_.begin(), self.pending_controls_.end(),
        context.ticks, [](long long tick, const AppliedControl &queued) {
            return tick < queued.tick;
        });
    for (auto command = self.pending_controls_.begin(); command != ready;
         ++command) {
        self.control_history_.push_back(
            {context.ticks, command->type, command->value});
        switch (command->type) {
        case ControlType::Pedal:
            self.pedal_pull_m_ = command->value;
            self.pedal_target_m_ = command->value;
            self.pedal_applied_m_ = command->value;
            self.pedal_target_active_ = false;
            self.pedal_override_ = true;
            break;
        case ControlType::PedalTarget:
            self.pedal_target_m_ = command->value;
            self.pedal_target_active_ = true;
            self.pedal_override_ = true;
            break;
        case ControlType::Load:
            self.load_torque_nm_ = command->value;
            self.load_override_ = true;
            break;
        case ControlType::VehicleSpeed:
            context.vehicle_speed_target_kmh = command->value;
            break;
        case ControlType::Gear:
            if (context.drivetrain)
                context.drivetrain->set_gear(static_cast<int>(command->value));
            break;
        case ControlType::ClutchPressure:
            if (context.drivetrain)
                context.drivetrain->set_clutch_pressure(command->value);
            break;
        case ControlType::Starter:
            self.starter_engaged_ = command->value != 0.0;
            self.starter_override_ = true;
            break;
        case ControlType::Key:
            context.key_on = command->value != 0.0;
            if (!context.key_on) {
                self.starter_engaged_ = false;
                self.starter_override_ = true;
            }
            break;
        case ControlType::Pause:
            self.paused_ = true;
            ++self.pace_generation_;
            break;
        case ControlType::Resume:
            self.paused_ = false;
            self.step_ticks_remaining_ = 0;
            self.step_event_mode_ = false;
            self.pace_deadline_ = std::chrono::steady_clock::now();
            ++self.pace_generation_;
            break;
        case ControlType::StepTicks:
        case ControlType::StepIgnition:
        case ControlType::StepInjector:
        case ControlType::StepSpark:
        case ControlType::StepCombustion:
        case ControlType::StepMisfire:
        case ControlType::StepLamp: {
            const auto amount = static_cast<long long>(command->value);
            if (amount > std::numeric_limits<long long>::max() -
                             self.step_ticks_remaining_) {
                context.running.store(false);
                break;
            }
            self.step_ticks_remaining_ += amount;
            if (command->type == ControlType::StepTicks) {
                self.step_event_mode_ = false;
            } else {
                self.step_event_mode_ = true;
                switch (command->type) {
                case ControlType::StepIgnition:
                    self.step_event_type_ =
                        ma17::EmulatorEventType::IgnitionPin;
                    break;
                case ControlType::StepInjector:
                    self.step_event_type_ =
                        ma17::EmulatorEventType::InjectorPin;
                    break;
                case ControlType::StepSpark:
                    self.step_event_type_ = ma17::EmulatorEventType::Spark;
                    break;
                case ControlType::StepCombustion:
                    self.step_event_type_ = ma17::EmulatorEventType::Combustion;
                    break;
                case ControlType::StepMisfire:
                    self.step_event_type_ = ma17::EmulatorEventType::Misfire;
                    break;
                case ControlType::StepLamp:
                    self.step_event_type_ =
                        ma17::EmulatorEventType::LampCandidate;
                    break;
                case ControlType::Pedal:
                case ControlType::PedalTarget:
                case ControlType::Load:
                case ControlType::VehicleSpeed:
                case ControlType::Gear:
                case ControlType::ClutchPressure:
                case ControlType::Starter:
                case ControlType::Key:
                case ControlType::Pause:
                case ControlType::Resume:
                case ControlType::StepTicks:
                    break;
                }
            }
            break;
        }
        }
    }
    self.pending_controls_.erase(self.pending_controls_.begin(), ready);
    self.flush_session_actions(context.ticks);
    if (self.pedal_target_active_ && context.throttle) {
        if (self.last_pedal_tick_ < 0) {
            self.last_pedal_tick_ = context.ticks;
            self.pedal_applied_m_ = context.throttle->cable_pull_m();
        }
        const long long elapsed = std::max(0LL, context.ticks - self.last_pedal_tick_);
        self.last_pedal_tick_ = context.ticks;
        if (elapsed > 0) {
            const double max_step_m = 0.016 * static_cast<double>(elapsed) / 990000.0;
            const double delta = std::clamp(self.pedal_target_m_ - self.pedal_applied_m_,
                                            -max_step_m, max_step_m);
            self.pedal_applied_m_ += delta;
        }
        context.throttle->set_cable_pull_m(self.pedal_applied_m_);
    } else if (self.pedal_override_ && context.throttle) {
        self.pedal_applied_m_ = self.pedal_pull_m_;
        self.last_pedal_tick_ = context.ticks;
        context.throttle->set_cable_pull_m(self.pedal_pull_m_);
    }
    if (self.load_override_) {
        context.load_step_tick = 1;
        context.load_torque_nm = self.load_torque_nm_;
    }
    if (self.starter_override_)
        context.starter_stop_tick =
            self.starter_engaged_ && context.key_on
                ? context.ticks + 2 * self.normal_batch_steps_
                : 0;
    if (context.ticks == 0) {
        while (self.paused_ && !self.cancel_.load()) {
            if (self.step_ticks_remaining_ > 0) {
                const int requested = static_cast<int>(
                    std::min(self.step_ticks_remaining_,
                             static_cast<long long>(self.normal_batch_steps_)));
                context.steps_per_batch =
                    self.batch_steps_to_next_control(context.ticks, requested);
                self.step_batch_active_ = true;
                self.worker_waiting_ = false;
                break;
            }
            self.worker_waiting_ = true;
            self.wake_.wait(lock);
        }
        self.worker_waiting_ = false;
        if (self.cancel_.load())
            context.running.store(false);
    }
    if (!self.paused_)
        context.steps_per_batch = self.batch_steps_to_next_control(
            context.ticks, self.normal_batch_steps_);
}

void SimSession::run() {
    std::vector<char *> argv;
    argv.reserve(args_.size());
    for (auto &arg : args_)
        argv.push_back(arg.data());
    // The physics models (Drivetrain, ClutchCoupling, CrankDynamics) reject
    // invalid input with exceptions. On this worker thread an uncaught one
    // would call std::terminate, so stop the simulation and publish why.
    try {
        result_.store(ma17::run_cli(
            static_cast<int>(argv.size()), argv.data(),
            {receive_snapshot, receive_event, this, &cancel_, apply_controls}));
    } catch (const std::exception &error) {
        record_fault(error.what());
        result_.store(1);
    } catch (...) {
        record_fault("unknown simulation exception");
        result_.store(1);
    }
    finished_.store(true);
    wake_.notify_all();
}

void SimSession::record_fault(const char *reason) {
    {
        std::lock_guard lock(mutex_);
        fault_reason_ = reason ? reason : "unknown";
        paused_ = true;
        ++pace_generation_;
    }
    faulted_.store(true);
    std::fprintf(stderr, "[LAB-SIM-FAULT] %s\n", fault_reason().c_str());
}

std::string SimSession::fault_reason() const {
    std::lock_guard lock(mutex_);
    return fault_reason_;
}

} // namespace lab
