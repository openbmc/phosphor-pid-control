// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2017 Google Inc

#include "config.h"

#include "fancontroller.hpp"

#include "ec/pid.hpp"
#include "fan.hpp"
#include "pidcontroller.hpp"
#include "tuning.hpp"
#include "util.hpp"
#include "zone_interface.hpp"

#include <phosphor-logging/lg2.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <exception>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace pid_control
{

std::unique_ptr<PIDController> FanController::createFanPid(
    ZoneInterface* owner, const std::string& id,
    const std::vector<std::string>& inputs, const ec::pidinfo& initial)
{
    if (inputs.size() == 0)
    {
        return nullptr;
    }
    auto fan = std::make_unique<FanController>(id, inputs, owner);
    ec::pid_info_t* info = fan->getPIDInfo();

    initializePIDStruct(info, initial);

    return fan;
}

double FanController::inputProc(void)
{
    double value = 0.0;
    std::vector<double> values;
    std::vector<double>::iterator result;

    try
    {
        for (const auto& name : _inputs)
        {
            // Read the unscaled value, to correctly recover the RPM
            value = _owner->getCachedValues(name).unscaled;

            /* If we have a fan we can't read, its value will be 0 for at least
             * some boards, while others... the fan will drop off dbus (if
             * that's how it's being read and in that case its value will never
             * be updated anymore, which is relatively harmless, except, when
             * something tries to read its value through IPMI, and can't, they
             * sort of have to guess -- all the other fans are reporting, why
             * not this one?  Maybe it's unable to be read, so it's "bad."
             */
            if (!(std::isfinite(value)))
            {
                continue;
            }
            if (value <= 0.0)
            {
                continue;
            }

            values.push_back(value);
        }
    }
    catch (const std::exception& e)
    {
        lg2::error("Exception on inputProc: {ERROR}", "ERROR", e);
        throw;
    }

    /* Reset the value from the above loop. */
    value = 0.0;
    if (values.size() > 0)
    {
        /* the fan PID algorithm was unstable with average, and seemed to work
         * better with minimum.  I had considered making this choice a variable
         * in the configuration, and it's a nice-to-have..
         */
        result = std::min_element(values.begin(), values.end());
        value = *result;
    }

    return value;
}

double FanController::setptProc(void)
{
    double maxRPM = _owner->getMaxSetPointRequest();

    // store for reference, and check if more or less.
    double prev = getSetpoint();

    if (maxRPM > prev)
    {
        setFanDirection(FanSpeedDirection::UP);
    }
    else if (prev > maxRPM)
    {
        setFanDirection(FanSpeedDirection::DOWN);
    }
    else
    {
        setFanDirection(FanSpeedDirection::NEUTRAL);
    }

    setSetpoint(maxRPM);

    return (maxRPM);
}

void FanController::outputProc(double value)
{
    double percent = value;

    /* If doing tuning, don't go into failsafe mode. */
    if (!tuningEnabled)
    {
        bool failsafeCurrState = _owner->getFailSafeMode();

        // Note when failsafe state transitions happen
        if (failsafePrevState != failsafeCurrState)
        {
            failsafePrevState = failsafeCurrState;
            failsafeTransition = true;
        }

        if (failsafeCurrState)
        {
            double failsafePercent = _owner->getFailSafePercent();

            if constexpr (STRICT_FAILSAFE_PWM)
            {
                // Unconditionally replace the computed PWM with the
                // failsafe PWM if STRICT_FAILSAFE_PWM is defined.
                percent = failsafePercent;
            }
            else
            {
                // Ensure PWM is never lower than the failsafe PWM.
                // The computed PWM is still allowed to rise higher than
                // failsafe PWM if STRICT_FAILSAFE_PWM is NOT defined.
                // This is the default behavior.
                if (percent < failsafePercent)
                {
                    percent = failsafePercent;
                }
            }

            auto* info = getPIDInfo();
            if (info->slewNeg != 0.0)
            {
                percent =
                    std::max(percent, _lastDuty + info->slewNeg * info->ts);
                info->lastOutput = percent;
            }
            if (info->slewPos != 0.0)
            {
                percent =
                    std::min(percent, _lastDuty + info->slewPos * info->ts);
                info->lastOutput = percent;
            }
        }

        // Always print if debug enabled
        if (debugEnabled)
        {
            lg2::debug(
                "Zone {ZONE} fans, {STATE} mode, output pwm: {PWM_VALUE}",
                "ZONE", _owner->getZoneID(), "STATE",
                (failsafeCurrState ? "failsafe" : "normal"), "PWM_VALUE",
                percent);
        }
        else
        {
            // Only print once per transition when not debugging
            if (failsafeTransition)
            {
                failsafeTransition = false;
                lg2::info(
                    "Zone {ZONE} fans, {STATE} mode, output pwm: {PWM_VALUE}",
                    "ZONE", _owner->getZoneID(), "STATE",
                    (failsafeCurrState ? "entering failsafe"
                                       : "returning to normal"),
                    "PWM_VALUE", percent);

                std::map<std::string, std::pair<std::string, double>>
                    failSensorList = _owner->getFailSafeSensors();
                for (const auto& it : failSensorList)
                {
                    lg2::info("Fail sensor: {SENSOR}, reason: {REASON}",
                              "SENSOR", it.first, "REASON", it.second.first);
                }
            }
        }
    }
    else
    {
        if (debugEnabled)
        {
            lg2::debug(
                "Zone {ZONE} fans, tuning mode, bypassing failsafe, output pwm: {PWM_VALUE}",
                "ZONE", _owner->getZoneID(), "PWM_VALUE", percent);
        }
    }

    _lastDuty = percent;

    // value and kFanFailSafeDutyCycle are 10 for 10% so let's fix that.
    percent /= 100.0;

    // PidSensorMap for writing.
    for (const auto& it : _inputs)
    {
        auto sensor = _owner->getSensor(it);
        auto redundantWrite = _owner->getRedundantWrite();
        int64_t rawWritten = -1;
        sensor->write(percent, redundantWrite, &rawWritten);

        // The outputCache will be used later,
        // to store a record of the PWM commanded,
        // so that this information can be included during logging.
        auto unscaledWritten = static_cast<double>(rawWritten);
        _owner->setOutputCache(sensor->getName(), {percent, unscaledWritten});
    }

    return;
}

FanController::~FanController()
{
    if constexpr (!OFFLINE_FAILSAFE_PWM)
    {
        return;
    }
    double percent = _owner->getFailSafePercent();
    if (debugEnabled)
    {
        lg2::debug("Zone {ZONE} offline fans output pwm: {PWM_VALUE}", "ZONE",
                   _owner->getZoneID(), "PWM_VALUE", percent);
    }

    // value and kFanFailSafeDutyCycle are 10 for 10% so let's fix that.
    percent /= 100.0;

    // PidSensorMap for writing.
    for (const auto& it : _inputs)
    {
        auto sensor = _owner->getSensor(it);
        auto redundantWrite = _owner->getRedundantWrite();
        int64_t rawWritten;
        sensor->write(percent, redundantWrite, &rawWritten);

        // The outputCache will be used later,
        // to store a record of the PWM commanded,
        // so that this information can be included during logging.
        auto unscaledWritten = static_cast<double>(rawWritten);
        _owner->setOutputCache(sensor->getName(), {percent, unscaledWritten});
    }
}

} // namespace pid_control
