// === runtime_pacing_test.cpp =========================================================================================
//                                               Sen Infrastructure
//                   Released under the Apache License v2.0 (SPDX-License-Identifier Apache-2.0).
//                                    See the LICENSE.txt file for more information.
//                   © Airbus SAS, Airbus Helicopters, and Airbus Defence and Space SAU/GmbH/SAS.
// =====================================================================================================================

#include "sen/core/base/duration.h"
#include "sen/core/base/timestamp.h"
#include "sen/kernel/component_api.h"
#include "sen/kernel/kernel.h"
#include "sen/kernel/kernel_config.h"
#include "sen/kernel/test_kernel.h"
#include "stl/sen/kernel/basic_types.stl.h"
#include "stl/sen/kernel/kernel_objects.stl.h"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <exception>
#include <future>
#include <limits>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace sen::kernel
{
namespace
{

using namespace std::chrono_literals;
using WallClock = std::chrono::steady_clock;

/// @test The local kernel API scales virtual timestamps while keeping the virtual scheduler at 10 Hz.
TEST(RuntimePacing, ChangesLogicalTimeThroughTheLocalBusInVirtualMode)
{
  TestComponent component;
  std::optional<RuntimePacing> pacing;
  bool sleepRejected = false;
  bool invalidCompressionRejected = false;
  bool zeroCompressionRejected = false;
  bool compressionAboveOneRejected = false;
  bool tenThousandTimesAccepted = false;
  std::vector<TimeStamp> samples;

  component.onRun(
    [&](RunApi& api)
    {
      const auto subscription = api.selectAllFrom<KernelApiInterface>(
        "local.kernel",
        [&](const auto& added)
        {
          auto* kernelApi = *added.begin();
          kernelApi->setSleepFactor(0.0,
                                    {api.getWorkQueue(), [&](const auto& result) { sleepRejected = result.isError(); }});
          kernelApi->setTimeCompression(std::numeric_limits<double>::quiet_NaN(),
                                        {api.getWorkQueue(),
                                         [&](const auto& result) { invalidCompressionRejected = result.isError(); }});
          kernelApi->setTimeCompression(0.0,
                                        {api.getWorkQueue(),
                                         [&](const auto& result) { zeroCompressionRejected = result.isError(); }});
          try
          {
            kernelApi->setTimeCompression(1.1);
          }
          catch (const std::exception&)
          {
            compressionAboveOneRejected = true;
          }
          kernelApi->setTimeCompression(0.0001,
                                        {api.getWorkQueue(),
                                         [&](const auto& result) { tenThousandTimesAccepted = !result.isError(); }});
          kernelApi->setTimeCompression(0.4);
          kernelApi->getRuntimePacing({api.getWorkQueue(),
                                       [&](const auto& result)
                                       {
                                         if (!result.isError())
                                         {
                                           pacing = result.getValue();
                                         }
                                       }});
        });
      return api.execLoop(100ms,
                          [&]()
                          {
                            if (pacing)
                            {
                              samples.push_back(api.getTime());
                            }
                          });
    });

  TestKernel kernel(&component);
  const auto deadline = WallClock::now() + 3s;
  while (!pacing && WallClock::now() < deadline)
  {
    kernel.step();
    std::this_thread::sleep_for(1ms);
  }
  ASSERT_TRUE(pacing.has_value());
  EXPECT_FALSE(pacing->sleepFactor.has_value());
  EXPECT_EQ(pacing->timeCompression, 0.4);
  EXPECT_TRUE(sleepRejected);
  EXPECT_TRUE(invalidCompressionRejected);
  EXPECT_TRUE(zeroCompressionRejected);
  EXPECT_TRUE(compressionAboveOneRejected);
  EXPECT_TRUE(tenThousandTimesAccepted);

  const auto before = kernel.getTime();
  kernel.step(3);
  EXPECT_EQ(kernel.getTime() - before, Duration {300ms});
  ASSERT_EQ(samples.size(), 4U);
  EXPECT_EQ(samples[2] - samples[1], Duration {250ms});
  EXPECT_EQ(samples[3] - samples[2], Duration {250ms});
}

struct Sample
{
  WallClock::time_point wallTime;
  TimeStamp logicalTime;
};

/// @test Changing the remaining wait changes the wall cadence and keeps the scaled clock.
TEST(RuntimePacing, ChangesSleepIndependentlyOfLogicalTimeInRealMode)
{
  constexpr std::array sleepFactors {1.0, 0.5, 0.0, 1.0};
  constexpr std::size_t samplesPerPhase = 8U;
  using PhaseSamples = std::array<Sample, samplesPerPhase>;
  using Samples = std::array<PhaseSamples, sleepFactors.size()>;
  std::promise<Samples> completed;
  auto completion = completed.get_future();

  TestComponent component;
  component.onRun(
    [&](RunApi& api)
    {
      KernelApiInterface* kernelApi = nullptr;
      const auto subscription = api.selectAllFrom<KernelApiInterface>(
        "local.kernel", [&](const auto& added) { kernelApi = *added.begin(); });

      Samples samples {};
      std::size_t phase = 0U;
      std::size_t sample = 0U;
      bool requested = false;
      bool applied = false;
      const auto onApplied = [&](const auto& result) { applied = !result.isError(); };

      return api.execLoop(100ms,
                          [&]()
                          {
                            if (!kernelApi || phase == samples.size())
                            {
                              return;
                            }
                            if (!requested)
                            {
                              requested = true;
                              if (phase == 0U)
                              {
                                kernelApi->setTimeCompression(0.1, {api.getWorkQueue(), onApplied});
                              }
                              else
                              {
                                kernelApi->setSleepFactor(sleepFactors[phase], {api.getWorkQueue(), onApplied});
                              }
                            }
                            if (applied)
                            {
                              samples[phase][sample++] = {WallClock::now(), api.getTime()};
                              if (sample == samplesPerPhase)
                              {
                                ++phase;
                                sample = 0U;
                                requested = false;
                                applied = false;
                                if (phase == samples.size())
                                {
                                  completed.set_value(samples);
                                }
                              }
                            }
                          },
                          false);
    });

  KernelConfig config;
  auto params = config.getParams();
  params.runMode = RunMode::realTime;
  params.crashReportDisabled = true;
  config.setParams(std::move(params));
  KernelConfig::ComponentToLoad toLoad;
  toLoad.component.instance = &component;
  toLoad.component.info.name = "runtime-pacing-test";
  toLoad.config.group = 2U;
  config.addToLoad(std::move(toLoad));

  Kernel kernel(std::move(config));
  const auto runResult = kernel.run(KernelBlockMode::doNotBlock);
  const auto status = completion.wait_for(8s);
  kernel.requestStop();
  ASSERT_EQ(runResult, 0);
  ASSERT_EQ(status, std::future_status::ready);
  const auto samples = completion.get();

  const auto elapsed = [](const PhaseSamples& phase) { return phase.back().wallTime - phase[1].wallTime; };
  EXPECT_GE(elapsed(samples[0]), 450ms);
  EXPECT_GE(elapsed(samples[1]), 150ms);
  EXPECT_LT(elapsed(samples[1]), 450ms);
  EXPECT_LT(elapsed(samples[2]), 150ms);
  EXPECT_GE(elapsed(samples[3]), 450ms);

  for (const auto& phase: samples)
  {
    const auto elapsedLogicalTime = phase.back().logicalTime - phase[1].logicalTime;
    EXPECT_GE(elapsedLogicalTime, Duration {6s});
  }
  EXPECT_EQ(samples[2].back().logicalTime - samples[2][1].logicalTime, Duration {6s});
}

}  // namespace
}  // namespace sen::kernel
