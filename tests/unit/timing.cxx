/* This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This software is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

#include <gtest/gtest.h>

#include <core/Timer.h>
#include <core/time.h>

using namespace std::chrono;

TEST(Timing, RoundsUpAndClampsPastDeadline)
{
  core::Clock::time_point start(seconds(2147483647));
  auto end = start + seconds(1) + microseconds(1);

  EXPECT_EQ(core::msBetween(start, end), 1001u);
  EXPECT_EQ(core::msBetween(start, start + microseconds(1)), 1u);
  EXPECT_EQ(core::msBetween(end, start), 0u);
  EXPECT_EQ(core::msBetween(start, start), 0u);
}

TEST(Timing, LongIntervals)
{
  core::Clock::time_point start(seconds(2208988800LL));

  EXPECT_EQ(core::msBetween(start, start + minutes(90)), 5400000u);
  EXPECT_EQ(core::msBetween(start, start + hours(24)), 86400000u);
  EXPECT_EQ(core::msBetween(start, start + milliseconds(UINT_MAX)), UINT_MAX);
  EXPECT_EQ(core::msBetween(start, start + milliseconds(UINT_MAX) +
                            microseconds(1)), UINT_MAX);
}

TEST(Timing, LongTimerDeadline)
{
  struct Callback : core::Timer::Callback {
    void handleTimeout(core::Timer*) override { ADD_FAILURE(); }
  } callback;
  core::Timer timer(&callback);

  timer.start(INT_MAX);
  EXPECT_GT(core::Timer::getNextTimeout(), INT_MAX / 2);
  EXPECT_GT(core::Timer::checkTimeouts(), INT_MAX / 2);
  timer.stop();
  EXPECT_EQ(core::Timer::getNextTimeout(), -1);
}

TEST(Timing, SecondsToMillisecondsSaturates)
{
  EXPECT_EQ(core::secsToMillis(0), 0);
  EXPECT_EQ(core::secsToMillis(INT_MAX / 1000), (INT_MAX / 1000) * 1000);
  EXPECT_EQ(core::secsToMillis(INT_MAX / 1000 + 1), INT_MAX);
  EXPECT_EQ(core::secsToMillis(INT_MAX), INT_MAX);
}
