// Copyright (c) 2021 - Stefan de Bruijn, Mitch Bradley
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "Homing.h"

#include "System.h"    // sys.*
#include "Stepper.h"   // st_wake
#include "Protocol.h"  // protocol_handle_events
#include "Planner.h"   // plan_get_current_block
#include "Limit.h"     // ambiguousLimit
#include "Machine/Axes.h"
#include "Machine/MachineConfig.h"  // config

#include <cmath>

namespace Machine {
    // Calculate the motion for the next homing move.
    //  Input: motors - the motors that should participate in this homing cycle
    //  Input: phase - one of PrePulloff, FastApproach, Pulloff0, SlowApproach, Pulloff1, Pulloff2
    //  Return: settle - the maximum delay time of all the axes

    // For multi-axis homing, we use the per-axis rates and travel limits to compute
    // a target vector and a feedrate as follows:
    // The goal is for each axis to travel at its specified rate, and for the
    // maximum travel to be enough for each participating axis to reach its limit.
    // For the rate goal, the axis components of the target vector must be proportional
    // to the per-axis rates, and the overall feed rate must be the magnitude of the
    // vector of per-axis rates.
    // For the travel goal, the axis components of the target vector must be scaled
    // according to the one that would take the longest.
    // The time to complete a maxTravel move for a given feedRate is maxTravel/feedRate.
    // We compute that time for all axes in the homing cycle, then find the longest one.
    // Then we scale the travel distances for the other axes so they would complete
    // at the same time.

    const uint32_t MOTOR0 = 0xffff;
    const uint32_t MOTOR1 = 0xffff0000;

    Homing::Phase   Homing::_phase         = Phase::None;
    AxisMask        Homing::_cycleAxes     = 0;
    AxisMask        Homing::_phaseAxes     = 0;
    AxisMask        Homing::direction_mask = 0;
    MotorMask       Homing::_cycleMotors   = 0;
    MotorMask       Homing::_phaseMotors;
    std::queue<int> Homing::_remainingCycles;
    uint32_t        Homing::_settling_ms;

    uint32_t Homing::_runs;

    AxisMask Homing::_unhomed_axes = 0;  // Bitmap of axes whose position is unknown

    bool Homing::axis_is_homed(axis_t axis) {
        return bitnum_is_false(_unhomed_axes, axis);
    }
    void Homing::set_axis_homed(axis_t axis) {
        clear_bitnum(_unhomed_axes, axis);
    }
    void Homing::set_axis_unhomed(axis_t axis) {
        set_bitnum(_unhomed_axes, axis);
    }
    void Homing::set_all_axes_unhomed() {
        if (config->_start->_mustHome) {
            _unhomed_axes = Machine::Axes::homingMask;
        }
    }
    void Homing::set_all_axes_homed() {
        _unhomed_axes = 0;
    }

    AxisMask Homing::unhomed_axes() {
        return _unhomed_axes;
    }

    const char* Homing::_phaseNames[] = {
        "None", "PrePulloff", "FastApproach", "Pulloff0", "SlowApproach", "Pulloff1", "Pulloff2", "CycleDone",
    };

    static MotorMask limited() {
        return Machine::Axes::posLimitMask | Machine::Axes::negLimitMask;
    }

    void Homing::cycleStop() {
        log_debug("CycleStop " << phaseName(_phase));
        if (approach()) {
            // Cycle stop while approaching means that we did not hit
            // a limit switch in the programmed distance
            fail(ExecAlarm::HomingFailApproach);
            report_realtime_status(allChannels);
            return;
        }

        // Rearm limit switches before checking them in pulloff phases
        // This allows inactive events to clear the limit bits
        if (_phase == Pulloff0 || _phase == Pulloff1 || _phase == Pulloff2) {
            config->_kinematics->rearmLimits(_phaseAxes, _phaseMotors);
        }

        mc_dwell(10);  // Run the protocol loop to handle switch events after rearm

        // Cycle stop in pulloff is success unless
        // the limit switches are still active.
        if (limited() & _phaseMotors) {
            // Homing failure: Limit switch still engaged after pull-off motion
            fail(ExecAlarm::HomingFailPulloff);
            return;
        }
        // Normal termination for pulloff cycle
        _phaseMotors = 0;

        // Advance to next cycle
        if (!Stepper::reset()) {  // Stop steppers and reset step segment buffer
            fail(ExecAlarm::HomingFailReset);
            return;
        }
        delay_ms(_settling_ms);  // Delay to allow transient dynamics to dissipate.

        nextPhase();
    }

    void Homing::nextPhase() {
        _phase = static_cast<Phase>(static_cast<int>(_phase) + 1);

        if (_phase == SlowApproach && _runs == 1) {
            // If this is the last approach/pulloff run, skip past the Pulloff1 phase
            _phase = Pulloff2;
        } else if (_phase == Pulloff2 && --_runs > 1) {
            // If we haven't done all of the runs, go back to the SlowApproach phase
            _phase = SlowApproach;
        }

        log_debug("Homing nextPhase " << phaseName(_phase));

        // Tell the motors which approach phase is active so that drivers
        // with phase-dependent settings can retune for the seek vs feed rate.
        if (_phase == FastApproach || _phase == SlowApproach) {
            Axes::set_homing_phase(_cycleAxes, _phase == FastApproach);
        }

        if (_phase == CycleDone || (_phase == Phase::Pulloff2 && !needsPulloff2(_cycleMotors))) {
            set_mpos();
            nextCycle();
        } else {
            runPhase();
        }
    }

    void Homing::runPhase() {
        _phaseAxes   = _cycleAxes;
        _phaseMotors = _cycleMotors;

        // _phaseMotors can be 0 if set_homing_mode() either rejected all the
        // motors or handled them independently.  In that case we do not have
        // to run a conventional move-to-limit cycle.  Just skip to the end.
        if (!_phaseMotors) {
            _phase = static_cast<Phase>(static_cast<int>(Phase::CycleDone) - 1);
            nextPhase();
            return;
        }

        if (_phase == Phase::PrePulloff) {
            // A previous approach (including an aborted one) may have disarmed
            // a switch that has since released. Refresh it before deciding
            // whether an initial pull-off is actually required.
            config->_kinematics->rearmLimits(_phaseAxes, _phaseMotors);
            if (!mc_dwell(10) || _phase != Phase::PrePulloff) {
                return;
            }
            if (!(limited() & _phaseMotors)) {
                // No initial pulloff needed
                nextPhase();
                return;
            }
        }

        config->_kinematics->homing_move(_phaseAxes, _phaseMotors, _phase, _settling_ms);
    }

    void Homing::limitReached() {
        // As limit bits are set, let the kinematics system figure out what that
        // means in terms of axes, motors, and whether to stop and replan
        MotorMask limited = Machine::Axes::posLimitMask | Machine::Axes::negLimitMask;

        if (!approach()) {
            // Ignore limit switch chatter while pulling off
            return;
        }

        log_debug("Homing limited" << Axes::motorMaskToNames(limited));

        // limitReached modifies _phaseAxes and _phaseMotors according to the value of limited
        // It returns a flag that is true if the cycle is complete
        bool stop = config->_kinematics->limitReached(_phaseAxes, _phaseMotors, limited);

        // stop tells us whether we have to halt the motion and replan a new move to
        // complete the homing cycle for this set of axes.

        if (stop) {
            if (!Stepper::reset()) {  // Stop moving
                fail(ExecAlarm::HomingFailReset);
                return;
            }

            if (_phaseAxes) {
                log_debug("Homing replan with " << Axes::maskToNames(_phaseAxes));

                // If there are any axes that have not yet hit their limits, replan with
                // the remaining axes.
                config->_kinematics->homing_move(_phaseAxes, _phaseMotors, _phase, _settling_ms);
            } else {
                // If all axes have hit their limits, this phase is complete and
                // we can start the next one
                delay_ms(_settling_ms);  // Delay to allow transient dynamics to dissipate.
                nextPhase();
            }
        }
    }

    void Homing::done() {
        log_debug("Homing done");
        _phase = Phase::None;

        if (sys.abort()) {
            return;  // Did not complete. Alarm state set by mc_alarm.
        }
        // Homing cycle complete! Setup system for normal operation.
        // -------------------------------------------------------------------------------------
        // Sync gcode parser and planner positions to homed position.
        gc_sync_position();
        plan_sync_position();

        Stepping::endLowLatency();

        if (!sys.abort()) {
            set_state(unhomed_axes() ? State::Alarm : State::Idle);
            Stepper::go_idle();  // Set steppers to the settings idle state before returning.
            if (state_is(State::Idle)) {
                config->_macros->_after_homing.run(&allChannels);
            }
        }
    }

    void Homing::nextCycle() {
        // Start the next cycle in the queue
        if (state_is(State::Alarm)) {
            while (!_remainingCycles.empty()) {
                _remainingCycles.pop();
            }
            _phase = Phase::None;
            return;
        }
        if (_remainingCycles.empty()) {
            done();
            return;
        }
        _cycleAxes = _remainingCycles.front();
        _remainingCycles.pop();

        log_debug("Homing Cycle " << Axes::maskToNames(_cycleAxes));

        _cycleAxes &= Machine::Axes::homingMask;
        _cycleMotors = Axes::set_homing_mode(_cycleAxes, true);

        _phase = Phase::PrePulloff;
        _runs  = Axes::_homing_runs;
        runPhase();
    }

    void Homing::fail(ExecAlarm alarm) {
        _phase = Phase::None;  // The cycle is over; a stale approach phase must not outlive it
        Stepper::reset();      // Stop moving
        send_alarm(alarm);
        Axes::set_homing_mode(_cycleAxes, false);  // tell motors homing is done...failed
        config->_kinematics->rearmLimits(_cycleAxes, _cycleMotors);
        Axes::set_disable(Stepping::_idleMsecs != 255, false);
    }

    bool Homing::needsPulloff2(MotorMask motors) {
        AxisMask squaredAxes = motors & (motors >> 16);
        if (squaredAxes == 0) {
            // No axis has multiple motors
            return false;
        }

        auto axes   = config->_axes;
        auto n_axis = axes->_numberAxis;
        for (axis_t axis = X_AXIS; axis < n_axis; axis++) {
            if (bitnum_is_false(squaredAxes, axis)) {
                continue;
            }

            // check to see if the axis has different pulloffs for its motors
            if (axes->_axis[axis]->extraPulloff()) {
                return true;
            }
        }

        return false;
    }

    void Homing::set_mpos() {
        auto axes   = config->_axes;
        auto n_axis = axes->_numberAxis;

        float       mpos[MAX_N_AXIS];
        get_mpos(mpos);
        std::string homedAxes;
        // Replace coordinates homed axes with the homing values.
        for (axis_t axis = X_AXIS; axis < n_axis; axis++) {
            if (bitnum_is_true(_cycleAxes, axis)) {
                auto homing = axes->_axis[axis]->_homing;
                if (homing) {
                    set_axis_homed(axis);
                    mpos[axis] = homing->_mpos;
                    homedAxes += axes->axisName(axis);
                }
            }
        }
        log_msg("Homed:" << homedAxes);

        config->_kinematics->set_homed_mpos(mpos);

        sys.step_control = {};                     // Return step control to normal operation.
        axes->set_homing_mode(_cycleAxes, false);  // tell motors homing is done
    }

#if 0
    static std::string axisNames(AxisMask axisMask) {
        std::string retval = "";
        auto        n_axis = Axes::_numberAxis;
        for (axis_t axis = X_AXIS; axis < n_axis; axis++) {
            if (bitnum_is_true(axisMask, axis)) {
                retval += Machine::Axes::_names[axis];
            }
        }
        return retval;
    }
#endif

    bool Homing::request_allowed() {
        return state_is(State::Idle) || state_is(State::Alarm) || state_is(State::ConfigAlarm);
    }

    Error Homing::start_guarded(AxisMask axisMask) {
        if (!request_allowed()) {
            return Error::IdleError;
        }
        if (config->_control->pins_block_unlock()) {
            return Error::CheckStartupPins;
        }
        if (state_is(State::ConfigAlarm)) {
            return Error::ConfigurationInvalid;
        }
        if (!Machine::Axes::homingMask) {
            return Error::SettingDisabled;
        }
        if (config->_control->safety_door_ajar()) {
            return Error::CheckDoor;
        }

        // Defensive final guard: a homing request must not coexist with a
        // planner block or an active step generation, even if the state
        // predicate and the caller's synchronization raced with a new move.
        if (plan_get_current_block() != nullptr || sys.step_control.executeHold || sys.step_control.executeSysMotion) {
            return Error::IdleError;
        }

        run_cycles(axisMask);
        return Error::Ok;
    }

    // Construct a list of homing cycles to run.  If there are any
    // such cycles, enter Homing state and begin running the first
    // cycle.  The protocol loop will then respond to events and advance
    // the homing state machine through its phases.
    void Homing::run_cycles(AxisMask axisMask) {
        bool allCycles = axisMask == AllCycles;

        // Classify the request before any kinematic handoff.  Set-only axes
        // must never be handed to a kinematics handler that does not know
        // about them, and a kinematic refusal must not discard their position.
        AxisMask setMposAxes = 0;
        AxisMask motionAxes  = 0;
        auto     n_axis      = Axes::_numberAxis;
        for (axis_t axis = X_AXIS; axis < n_axis; axis++) {
            auto homing = Axes::_axis[axis]->_homing;
            if (!homing) {
                continue;
            }
            bool requested = allCycles ? homing->_cycle != 0 : bitnum_is_true(axisMask, axis);
            if (!requested) {
                continue;
            }
            if (homing->_cycle == set_mpos_only) {
                setMposAxes |= bitnum_to_mask(axis);
            } else if (!allCycles || homing->_cycle > 0) {
                motionAxes |= bitnum_to_mask(axis);
            }
        }

        auto applySetMpos = [&]() {
            if (!setMposAxes) {
                return;
            }

            float mpos[MAX_N_AXIS];
            get_mpos(mpos);
            for (axis_t axis = X_AXIS; axis < n_axis; axis++) {
                if (setMposAxes & bitnum_to_mask(axis)) {
                    mpos[axis] = Axes::_axis[axis]->_homing->_mpos;
                }
            }
            // Establish each set-only position, then declare it homed.  The
            // per-axis hook lets coupled kinematics update the motors they
            // need without recomputing unrelated origins.
            for (axis_t axis = X_AXIS; axis < n_axis; axis++) {
                if (setMposAxes & bitnum_to_mask(axis)) {
                    config->_kinematics->set_homed_axis(axis, mpos);
                    set_axis_homed(axis);
                }
            }
            log_msg("Homed:" << Axes::maskToNames(setMposAxes));
        };

        auto completeWithoutMotion = [&]() {
            sys.step_control = {};
            _cycleAxes       = 0;
            _cycleMotors     = 0;
            Stepping::beginLowLatency();
            done();
        };

        if (motionAxes && config->_kinematics->kinematics_homing(motionAxes)) {
            // The kinematics established the conventional axes.  Apply the
            // set-only positions afterwards because some kinematics use the
            // freshly homed motor positions to interpret the mpos array.
            applySetMpos();
            if (setMposAxes) {
                for (axis_t axis = X_AXIS; axis < n_axis; axis++) {
                    if (motionAxes & bitnum_to_mask(axis)) {
                        set_axis_homed(axis);
                    }
                }
                completeWithoutMotion();
            }
            return;
        }

        // Apply set-only axes before canHome() so a kinematic refusal cannot
        // discard a position that does not need a motion cycle.
        applySetMpos();

        if (motionAxes && !config->_kinematics->canHome(motionAxes)) {
            set_state(State::Alarm);
            return;
        }

        while (!_remainingCycles.empty()) {
            _remainingCycles.pop();
        }

        if (allCycles) {
            // Run all conventional homing cycles.  Set-mpos-only axes were
            // completed above and are intentionally not queued for motion.
            for (int cycle = 1; cycle <= MAX_N_AXIS; cycle++) {
                AxisMask cycleAxes = axis_mask_from_cycle(cycle);
                if (cycleAxes) {
                    _remainingCycles.push(cycleAxes);
                }
            }
        } else if (motionAxes) {
            _remainingCycles.push(motionAxes);
        }

        if (_remainingCycles.empty()) {
            if (setMposAxes) {
                // No motion is needed.  Use the normal completion path so the
                // final state and after_homing behave exactly as for a move
                // homing cycle.
                completeWithoutMotion();
            } else {
                log_error("No homing cycles defined");
                set_state(State::Alarm);
            }
            return;
        }

        Stepping::beginLowLatency();

        set_state(State::Homing);
        nextCycle();
    }

    AxisMask Homing::axis_mask_from_cycle(uint32_t cycle) {
        AxisMask axisMask = 0;
        auto     n_axis   = Axes::_numberAxis;
        for (axis_t axis = X_AXIS; axis < n_axis; axis++) {
            auto axisConfig = Axes::_axis[axis];
            auto homing     = axisConfig->_homing;
            if (homing && homing->_cycle == cycle) {
                set_bitnum(axisMask, axis);
            }
        }
        return axisMask;
    }
}
