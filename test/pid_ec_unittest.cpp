// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright OpenBMC Authors

#include "pid/ec/pid.hpp"

#include <gtest/gtest.h>

namespace pid_control
{
namespace
{

// A fan loop at 1 percent of output per 100 rpm, with feedforward giving half
// of the output.
ec::pid_info_t fanLoop()
{
    ec::pid_info_t info;
    info.ts = 0.1;
    info.proportionalCoeff = 0.002;
    info.integralCoeff = 0.01;
    info.feedFwdGain = 0.005;
    info.integralLimit = {0.0, 100.0};
    info.outLim = {0.0, 100.0};
    return info;
}

// Runs the loop on a fan that follows the output with a 2 second lag.
double rpmAfterTenMinutes(ec::pid_info_t info, double setpoint)
{
    double rpm = 3000.0;
    for (int i = 0; i < 6000; i++)
    {
        double output = ec::pid(&info, rpm, setpoint);
        rpm += info.ts / 2.0 * (100.0 * output - rpm);
    }
    return rpm;
}

TEST(PidEcTest, SteadyInputKeepsIntegralWithUnusedSlewLimit)
{
    // At the setpoint with a slew limit far too loose to act, the integral
    // has nothing to add up.
    ec::pid_info_t info = fanLoop();
    info.slewPos = 1000.0;
    info.slewNeg = -1000.0;

    EXPECT_DOUBLE_EQ(ec::pid(&info, 5000.0, 5000.0), 25.0);
    EXPECT_DOUBLE_EQ(ec::pid(&info, 5000.0, 5000.0), 25.0);
    EXPECT_DOUBLE_EQ(ec::pid(&info, 5000.0, 5000.0), 25.0);
    EXPECT_DOUBLE_EQ(info.integral, 0.0);
}

TEST(PidEcTest, FeedForwardAndSlewLimitReachSetpoint)
{
    ec::pid_info_t info = fanLoop();
    info.slewPos = 20.0;
    info.slewNeg = -20.0;

    EXPECT_NEAR(rpmAfterTenMinutes(info, 5000.0), 5000.0, 1.0);
}

TEST(PidEcTest, DerivativeIsNotAddedToIntegral)
{
    ec::pid_info_t info = fanLoop();
    info.feedFwdGain = 0.0;
    info.derivativeCoeff = 0.001;
    info.slewPos = 1000.0;
    info.slewNeg = -1000.0;

    ec::pid(&info, 4000.0, 5000.0);
    double integral = info.integral;
    ec::pid(&info, 3900.0, 5000.0);
    // error * integralCoeff * ts
    EXPECT_NEAR(info.integral - integral, 1.1, 1e-9);
}

TEST(PidEcTest, SlewLimitStillStopsWindup)
{
    ec::pid_info_t info = fanLoop();
    info.feedFwdGain = 0.0;
    info.slewPos = 1.0;

    ec::pid(&info, 5000.0, 5000.0);
    for (int i = 0; i < 50; i++)
    {
        ec::pid(&info, 0.0, 5000.0);
    }
    // 50 passes at 0.1 percent each
    EXPECT_NEAR(info.lastOutput, 5.0, 1e-9);
    EXPECT_DOUBLE_EQ(info.integral, 0.0);
}

} // namespace
} // namespace pid_control
