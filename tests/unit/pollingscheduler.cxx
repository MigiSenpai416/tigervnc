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

#include <x0vncserver/PollingScheduler.h>

class TestPollingScheduler : public PollingScheduler {
public:
  using PollingScheduler::PollingScheduler;
  using PollingScheduler::m_ratedDuration;

  void recordLongPass()
  {
    m_count = 17;
    m_idx = 1;
    m_durations[0] = m_durationSum = 3000000;
    m_errors[0] = m_errorSum = m_errorAbsSum = 3000000 - m_interval;
  }
};

TEST(PollingScheduler, CapsLargePollingInterval)
{
  TestPollingScheduler scheduler(INT_MAX);
  for (int pass = 0; pass < 9; ++pass)
    scheduler.newPass();
  EXPECT_EQ(scheduler.m_ratedDuration, 1000);
}

TEST(PollingScheduler, EstimatesLoadAfterLongPass)
{
  TestPollingScheduler scheduler(30);
  scheduler.newPass();
  scheduler.recordLongPass();
  scheduler.newPass();
  EXPECT_EQ(scheduler.m_ratedDuration, 500);
}
