/**
 * @file tests/unit/test_audio.cpp
 * @brief Test src/audio.*.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <bitset>
#include <cstdint>
#include <cstdio>
#include <format>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

// local includes
#include <src/audio.h>
#include <src/config.h>
#include <src/rtsp.h>
#include <src/stream.h>

namespace audio {
  void encodeThread(std::shared_ptr<safe::queue_t<std::vector<float>>> samples, config_t config, stream::session_t *channel_data);
}

using namespace audio;

TEST(LostAudioReportTest, IsRateLimited) {
  using namespace std::chrono_literals;
  const auto start = std::chrono::steady_clock::time_point {} + 1h;
  auto last_report = std::chrono::steady_clock::time_point {};
  double pending_ms = 0;

  // Nothing lost: nothing to report
  EXPECT_FALSE(lost_audio_report(0, "cause", start, last_report, pending_ms).has_value());

  // 20 ms lost: reported at once, since nothing was reported before
  auto first = lost_audio_report(20, "cause", start, last_report, pending_ms);
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(*first, "Lost 20 ms of audio: cause");
  EXPECT_EQ(last_report, start);
  EXPECT_EQ(pending_ms, 0);

  // 10 ms more within the interval: held back and accumulated
  EXPECT_FALSE(lost_audio_report(10, "cause", start + 5s, last_report, pending_ms).has_value());
  EXPECT_EQ(pending_ms, 10);

  // Another 30 ms once the interval has passed: reported together
  auto second = lost_audio_report(30, "cause", start + 10s, last_report, pending_ms);
  ASSERT_TRUE(second.has_value());
  EXPECT_EQ(*second, "Lost 40 ms of audio: cause");
  EXPECT_EQ(pending_ms, 0);
}

TEST(AudioLayoutTest, CustomMappingRemainsContiguousAndUsesAllEightChannels) {
  const stream_params_t params {8, 6, 2, {0, 1, 4, 5, 2, 3, 6, 7}};
  auto copy = params;
  EXPECT_EQ(copy.channelCount, 8);
  EXPECT_EQ(copy.streams, 6);
  EXPECT_EQ(copy.coupledStreams, 2);
  EXPECT_EQ(copy.mapping.size(), 8U);
  EXPECT_EQ(copy.mapping.back(), 7);
  EXPECT_EQ(copy.mapping.data() + 7, &copy.mapping[7]);
  copy.mapping[0] = 7;
  EXPECT_EQ(params.mapping[0], 0);
  EXPECT_EQ(stream_configs.size(), MAX_STREAM_CONFIG);
  EXPECT_EQ(stream_configs[HIGH_SURROUND71].channelCount, 8);
}

TEST(AudioPacketSessionTest, EncoderPreservesTheReceivingSession) {
  stream::config_t stream_config {};
  rtsp_stream::launch_session_t launch_session {};
  launch_session.gcm_key.resize(16);
  launch_session.iv.resize(16);
  auto session = stream::session::alloc(stream_config, launch_session);
  ASSERT_NE(session.get(), nullptr);
  config_t config {.packetDuration = 5, .channels = 2, .mask = 0x3};
  auto samples = std::make_shared<safe::queue_t<std::vector<float>>>();
  auto packets = mail::man->queue<packet_t>(mail::audio_packets);
  std::jthread worker([&samples, &config, &session] {
    audio::encodeThread(samples, config, session.get());
  });
  auto stop_worker = util::fail_guard([&samples] {
    samples->stop();
  });
  ASSERT_TRUE(samples->raise(std::vector<float>(480, 0.0F)));
  auto packet = packets->pop(2s);
  ASSERT_TRUE(packet);
  EXPECT_EQ(packet->first, session.get());
  EXPECT_GT(packet->second.size(), 0U);
}

struct AudioTest: PlatformTestSuite, testing::WithParamInterface<std::tuple<std::basic_string_view<char>, config_t>> {
  void SetUp() override {
    BaseTest::SetUp();
    m_config = std::get<1>(GetParam());
    m_mail = std::make_shared<safe::mail_raw_t>();
  }

  config_t m_config;
  safe::mail_t m_mail;
};

constexpr std::bitset<config_t::MAX_FLAGS> config_flags(const int flag = -1) {
  auto result = std::bitset<config_t::MAX_FLAGS>();
  if (flag >= 0) {
    result.set(flag);
  }
  return result;
}

INSTANTIATE_TEST_SUITE_P(
  Configurations,
  AudioTest,
  testing::Values(
    std::make_tuple("HIGH_STEREO", config_t {.packetDuration = 5, .channels = 2, .mask = 0x3, .customStreamParams = {}, .flags = config_flags(config_t::HIGH_QUALITY)}),
    std::make_tuple("SURROUND51", config_t {.packetDuration = 5, .channels = 6, .mask = 0x3F, .customStreamParams = {}, .flags = config_flags()}),
    std::make_tuple("SURROUND71", config_t {.packetDuration = 5, .channels = 8, .mask = 0x63F, .customStreamParams = {}, .flags = config_flags()}),
    std::make_tuple("SURROUND51_CUSTOM", config_t {5, 6, 0x3F, {6, 4, 2, {0, 1, 4, 5, 2, 3}}, config_flags(config_t::CUSTOM_SURROUND_PARAMS)})
  ),
  [](const auto &info) {
    return std::string(std::get<0>(info.param));
  }
);

TEST_P(AudioTest, TestEncode) {
  std::jthread timer([this] {
    // Terminate the audio capture after 100 ms
    std::this_thread::sleep_for(100ms);
    const auto shutdown_event = m_mail->event<bool>(mail::shutdown);
    const auto audio_packets = m_mail->queue<packet_t>(mail::audio_packets);
    shutdown_event->raise(true);
    audio_packets->stop();
  });
  std::jthread capture([this] {
    const auto packets = m_mail->queue<packet_t>(mail::audio_packets);
    const auto shutdown_event = m_mail->event<bool>(mail::shutdown);
    while (const auto packet = packets->pop()) {
      if (shutdown_event->peek()) {
        break;
      }
      if (auto packet_data = packet->second; packet_data.size() == 0) {
        FAIL() << "Empty packet data";
      }
    }
  });
  audio::capture(m_mail, m_config, nullptr);

  timer.join();
  capture.join();
}

namespace {
  /**
   * @brief Single configurable fake backend shared by routing, probe, and NVI tests.
   */
  class fake_audio_control_t: public platf::audio_control_t {
  public:
    /**
     * @brief Construct a fake controller with selectable keep-default capability and status.
     *
     * @param supports_keep Whether `supports_keep_default_sink()` returns true; false delegates to base.
     * @param set_sink_status Status returned from `set_sink()`.
     * @param keep_default Keep-default mode forwarded to `platf::audio_control_t`.
     * @param configured_sink Configured sink forwarded to `platf::audio_control_t`.
     */
    explicit fake_audio_control_t(bool supports_keep = false, int set_sink_status = 0, bool keep_default = false, std::string configured_sink = {}):
        platf::audio_control_t(keep_default, std::move(configured_sink)),
        supports_keep_ {supports_keep},
        set_sink_status_ {set_sink_status} {
    }

    int set_sink(const std::string &sink) override {
      std::lock_guard lock {calls_mutex_};
      set_sink_calls.push_back(sink);
      return set_sink_status_;
    }

    bool supports_keep_default_sink() const override {
      if (supports_keep_) {
        return true;
      }
      return platf::audio_control_t::supports_keep_default_sink();
    }

    std::unique_ptr<platf::mic_t> microphone(const std::uint8_t *, int, std::uint32_t, std::uint32_t, bool, bool) override {
      return nullptr;
    }

    bool is_sink_available(const std::string &sink) override {
      probed_sink = sink;
      return true;
    }

    std::optional<platf::sink_t> sink_info() override {
      return std::nullopt;
    }

    std::vector<std::string> set_sink_calls;  ///< Sinks passed to `set_sink()` in call order.
    std::string probed_sink;  ///< Most recent sink passed to `is_sink_available()`.

  private:
    std::mutex calls_mutex_;  ///< Guards `set_sink_calls` during concurrent NVI stress tests.
    bool supports_keep_;  ///< Whether capture-only selection is supported without swapping.
    int set_sink_status_;  ///< Status code returned by `set_sink()`.
  };

  /**
   * @brief Restore global audio config values when a test scope exits.
   */
  struct audio_config_guard_t {
    audio_config_guard_t() = default;
    audio_config_guard_t(const audio_config_guard_t &) = delete;
    audio_config_guard_t &operator=(const audio_config_guard_t &) = delete;
    audio_config_guard_t(audio_config_guard_t &&) = delete;
    audio_config_guard_t &operator=(audio_config_guard_t &&) = delete;

    bool keep_default_sink = config::audio.keep_default_sink;  ///< Saved keep_default_sink value.
    std::string sink = config::audio.sink;  ///< Saved audio_sink value.

    ~audio_config_guard_t() noexcept {
      try {
        config::audio.keep_default_sink = keep_default_sink;
        config::audio.sink = sink;
      } catch (...) {
        std::fputs("audio_config_guard_t: failed to restore audio config\n", stderr);
      }
    }
  };

  /**
   * @brief Virtual sink names shared by the capture-routing tests.
   */
  std::optional<platf::sink_t::null_t> test_null_sinks() {
    return platf::sink_t::null_t {"virtual-stereo", "virtual-surround51", "virtual-surround71"};
  }

  /**
   * @brief Case descriptor for `CaptureRoutingParamTest`.
   */
  struct routing_case_t {
    bool keep_default_requested;  ///< Requested keep_default_sink flag.
    bool supports_keep;  ///< Backend keep-default capability.
    bool host_audio;  ///< Moonlight HOST_AUDIO flag.
    int channels;  ///< Stream channel count.
    std::string_view config_sink;  ///< Configured audio_sink value.
    bool with_null_sinks;  ///< Whether backend reports null virtual sinks.
    sink_action_e expected_action;  ///< Expected startup action.
    std::string_view expected_target;  ///< Expected sink target name.
  };

  /**
   * @brief Case descriptor for `SinkAvailabilityProbeParamTest`.
   */
  struct probe_case_t {
    bool keep_default;  ///< Configured keep_default_sink value.
    bool supports_keep;  ///< Backend keep-default capability.
    std::string_view host_sink;  ///< Saved host sink name.
    std::string_view config_sink;  ///< Configured audio_sink value.
    bool expected_available;  ///< Expected return value from `is_audio_ctx_sink_available()`.
    std::string_view expected_probe;  ///< Expected sink queried on `is_sink_available()`.
  };

  /**
   * @brief Case descriptor for `CaptureSinkDispatchParamTest`.
   */
  struct dispatch_case_t {
    sink_action_e action;  ///< Routing action to dispatch.
    std::string_view target;  ///< Routing target sink.
    bool supports_keep;  ///< Backend keep-default capability.
    int set_sink_status;  ///< Simulated `set_sink()` return status.
    bool expected_ok;  ///< Expected return value from `select_audio_capture_sink()`.
    std::vector<std::string> expected_set_calls;  ///< Expected `set_sink()` calls.
    std::string_view expected_recorded;  ///< Expected `recorded_sink()` after dispatch.
    bool expected_restore;  ///< Expected `restore_sink` flag for `audio_ctx_t`.
  };
}  // namespace

static_assert(resolve_availability_probe_sink(true, true, "host", "cfg") == "cfg");
static_assert(resolve_availability_probe_sink(true, true, "host", "") == "host");
static_assert(resolve_availability_probe_sink(true, false, "host", "cfg") == "host");
static_assert(resolve_availability_probe_sink(false, true, "host", "cfg") == "host");
static_assert(resolve_availability_probe_sink(false, true, "", "cfg") == "cfg");
static_assert(resolve_availability_probe_sink(false, false, "", "") == "");
static_assert(is_sunshine_virtual_sink(virtual_sink_stereo));
static_assert(is_sunshine_virtual_sink(virtual_sink_surround51));
static_assert(is_sunshine_virtual_sink(virtual_sink_surround71));
static_assert(!is_sunshine_virtual_sink("alsa_output.pci-0000_00_1f.3.analog-stereo"));
static_assert(!is_sunshine_virtual_sink(""));
static_assert(should_acquire_virtual_sink_lease(true, true, virtual_sink_stereo, true));
static_assert(should_acquire_virtual_sink_lease(true, true, virtual_sink_surround51, true));
static_assert(should_acquire_virtual_sink_lease(true, true, virtual_sink_surround71, true));
static_assert(!should_acquire_virtual_sink_lease(true, true, virtual_sink_stereo, false));
static_assert(!should_acquire_virtual_sink_lease(false, true, virtual_sink_stereo, true));
static_assert(!should_acquire_virtual_sink_lease(true, false, virtual_sink_stereo, true));
static_assert(!should_acquire_virtual_sink_lease(true, true, "custom-sink", true));

/**
 * @brief Parameterized checks for pure capture routing decisions.
 */
struct CaptureRoutingParamTest: testing::WithParamInterface<routing_case_t>, BaseTest {};

TEST_P(CaptureRoutingParamTest, ResolvesExpectedActionAndTarget) {
  const auto &tc = GetParam();
  const capture_routing_input_t input {
    .keep_default_requested = tc.keep_default_requested,
    .platform_supports_keep_default = tc.supports_keep,
    .host_audio_enabled = tc.host_audio,
    .channel_count = tc.channels,
    .host_sink = "hw-default",
    .config_sink = std::string {tc.config_sink},
    .null_sinks = tc.with_null_sinks ? test_null_sinks() : std::nullopt,
  };
  const auto routing = resolve_capture_routing(input);
  EXPECT_EQ(routing.action, tc.expected_action);
  EXPECT_EQ(routing.target, tc.expected_target);
}

INSTANTIATE_TEST_SUITE_P(
  RoutingMatrix,
  CaptureRoutingParamTest,
  testing::Values(
    routing_case_t {true, true, false, 2, "", true, sink_action_e::capture_only, "hw-default"},
    routing_case_t {true, true, true, 2, "", true, sink_action_e::capture_only, "hw-default"},
    routing_case_t {true, true, false, 2, "eq-sink", true, sink_action_e::capture_only, "eq-sink"},
    routing_case_t {true, true, true, 2, "eq-sink", true, sink_action_e::capture_only, "eq-sink"},
    routing_case_t {true, true, false, 2, "", false, sink_action_e::capture_only, "hw-default"},
    routing_case_t {false, true, false, 2, "", true, sink_action_e::swap_default, "virtual-stereo"},
    routing_case_t {false, true, false, 6, "", true, sink_action_e::swap_default, "virtual-surround51"},
    routing_case_t {false, true, false, 8, "", true, sink_action_e::swap_default, "virtual-surround71"},
    routing_case_t {false, true, false, 4, "", true, sink_action_e::none, "hw-default"},
    routing_case_t {false, true, true, 2, "eq-sink", true, sink_action_e::swap_default, "eq-sink"},
    routing_case_t {false, true, false, 2, "eq-sink", true, sink_action_e::swap_default, "eq-sink"},
    routing_case_t {true, false, false, 2, "", true, sink_action_e::swap_default, "virtual-stereo"},
    routing_case_t {false, true, false, 2, "", false, sink_action_e::none, "hw-default"}
  )
);

/**
 * @brief Verify action names and virtual-sink lease eligibility helpers.
 */
TEST(CaptureRoutingHelpersTest, NamesActionsAndEvaluatesLeaseEligibility) {
  EXPECT_EQ(sink_action_name(sink_action_e::none), "none");
  EXPECT_EQ(sink_action_name(sink_action_e::swap_default), "swap_default");
  EXPECT_EQ(sink_action_name(sink_action_e::capture_only), "capture_only");
  EXPECT_EQ(sink_action_name(static_cast<sink_action_e>(255)), "unknown");
  EXPECT_TRUE(is_sunshine_virtual_sink("sink-sunshine-stereo"));
  EXPECT_TRUE(is_sunshine_virtual_sink("sink-sunshine-surround51"));
  EXPECT_TRUE(is_sunshine_virtual_sink("sink-sunshine-surround71"));
  EXPECT_FALSE(is_sunshine_virtual_sink("custom-sink"));
  EXPECT_TRUE(should_acquire_virtual_sink_lease(true, true, "sink-sunshine-stereo", true));
  EXPECT_FALSE(should_acquire_virtual_sink_lease(true, true, "sink-sunshine-stereo", false));
  EXPECT_FALSE(should_acquire_virtual_sink_lease(false, true, "sink-sunshine-stereo", true));
  EXPECT_FALSE(should_acquire_virtual_sink_lease(true, false, "sink-sunshine-stereo", true));
  EXPECT_FALSE(should_acquire_virtual_sink_lease(true, true, "custom-sink", true));
}

/**
 * @brief Parameterized checks for availability probe sink selection.
 */
struct SinkAvailabilityProbeParamTest: testing::WithParamInterface<probe_case_t>, BaseTest {};

TEST_P(SinkAvailabilityProbeParamTest, ProbesExpectedSink) {
  const audio_config_guard_t guard;
  const auto &tc = GetParam();
  config::audio.keep_default_sink = tc.keep_default;
  config::audio.sink = std::string {tc.config_sink};

  auto control = std::make_unique<fake_audio_control_t>(tc.supports_keep, 0, tc.keep_default);
  auto *probed = control.get();
  audio_ctx_t ctx {};
  ctx.control = std::move(control);
  ctx.sink.host = std::string {tc.host_sink};

  EXPECT_EQ(is_audio_ctx_sink_available(ctx), tc.expected_available);
  EXPECT_EQ(probed->probed_sink, tc.expected_probe);
}

INSTANTIATE_TEST_SUITE_P(
  ProbeMatrix,
  SinkAvailabilityProbeParamTest,
  testing::Values(
    probe_case_t {true, true, "hw-default", "configured-sink", true, "configured-sink"},
    probe_case_t {true, true, "hw-default", "", true, "hw-default"},
    probe_case_t {false, true, "hw-default", "configured-sink", true, "hw-default"},
    probe_case_t {true, false, "hw-default", "configured-sink", true, "hw-default"},
    probe_case_t {false, false, "", "configured-sink", true, "configured-sink"},
    probe_case_t {false, false, "", "", false, ""}
  )
);

/**
 * @brief Missing platform controller reports sink availability as false.
 */
TEST(SinkAvailabilityProbeTest, MissingControlReturnsFalse) {
  const audio_ctx_t ctx {};
  EXPECT_FALSE(is_audio_ctx_sink_available(ctx));
}

/**
 * @brief Parameterized checks for NVI startup dispatch and restore flag symmetry.
 */
struct CaptureSinkDispatchParamTest: testing::WithParamInterface<dispatch_case_t>, BaseTest {};

TEST_P(CaptureSinkDispatchParamTest, DispatchesThroughNviShell) {
  const auto &tc = GetParam();
  fake_audio_control_t control {tc.supports_keep, tc.set_sink_status};
  const capture_routing_t routing {tc.action, std::string {tc.target}};

  EXPECT_EQ(select_audio_capture_sink(control, routing), tc.expected_ok);
  EXPECT_EQ(control.set_sink_calls, tc.expected_set_calls);
  EXPECT_EQ(control.recorded_sink(), tc.expected_recorded);
  EXPECT_EQ(routing.action == sink_action_e::swap_default, tc.expected_restore);
}

INSTANTIATE_TEST_SUITE_P(
  DispatchMatrix,
  CaptureSinkDispatchParamTest,
  testing::Values(
    dispatch_case_t {sink_action_e::capture_only, "hw-default", true, 0, true, {}, "hw-default", false},
    dispatch_case_t {sink_action_e::capture_only, "hw-default", false, 0, true, {"hw-default"}, "hw-default", false},
    dispatch_case_t {sink_action_e::capture_only, "hw-default", false, -1, false, {"hw-default"}, "", false},
    dispatch_case_t {sink_action_e::swap_default, "virtual-stereo", true, 0, true, {"virtual-stereo"}, "virtual-stereo", true},
    dispatch_case_t {sink_action_e::swap_default, "virtual-stereo", true, -1, false, {"virtual-stereo"}, "", true},
    dispatch_case_t {sink_action_e::none, "hw-default", true, 0, true, {}, "", false}
  )
);

/**
 * @brief The NVI shell records successful selections, ignores failures, and leaves restore untouched.
 */
TEST(BaseSinkRecordTest, RecordsSelectionsAndLeavesRestoreUntouched) {
  fake_audio_control_t control {true, 0, true, "pinned-sink"};
  EXPECT_TRUE(control.keep_default_sink());
  EXPECT_EQ(control.configured_sink(), "pinned-sink");
  EXPECT_EQ(control.recorded_sink(), "");
  EXPECT_EQ(control.select_sink("recorded-sink", platf::sink_route_mode_e::capture_only), 0);
  EXPECT_EQ(control.recorded_sink(), "recorded-sink");
  EXPECT_EQ(control.restore_sink("hw-default"), 0);
  EXPECT_EQ(control.recorded_sink(), "recorded-sink");
  EXPECT_EQ(control.select_sink("swap-sink", platf::sink_route_mode_e::swap_default), 0);
  EXPECT_EQ(control.recorded_sink(), "swap-sink");

  fake_audio_control_t failing {false, -1, false};
  EXPECT_FALSE(failing.keep_default_sink());
  EXPECT_FALSE(failing.supports_keep_default_sink());
  EXPECT_EQ(failing.select_sink("any-sink", platf::sink_route_mode_e::swap_default), -1);
  EXPECT_EQ(failing.recorded_sink(), "");
}

/**
 * @brief Concurrent select_sink/recorded_sink readers and writers stay consistent.
 *
 * The NVI shell serializes the recorded sink under one mutex, so hammering it
 * from several threads must never crash and every observed snapshot must be a
 * value some thread actually wrote (insertion into the witness set precedes
 * the write, so membership always holds).
 */
TEST(NviSelectSinkTest, ConcurrentSnapshotSafety) {
  fake_audio_control_t control;
  constexpr int thread_count = 4;
  constexpr int iterations = 200;

  std::mutex witness_mutex;
  std::set<std::string, std::less<>> written;

  auto writer = [&witness_mutex, &written, &control](int id) {
    for (int i = 0; i < iterations; ++i) {
      const std::string sink = std::format("sink-{}-{}", id, i);
      {
        std::lock_guard lock {witness_mutex};
        written.insert(sink);
      }
      EXPECT_EQ(control.select_sink(sink, platf::sink_route_mode_e::capture_only), 0);
      const std::string snapshot = control.recorded_sink();
      const std::lock_guard lock {witness_mutex};
      EXPECT_TRUE(written.contains(snapshot)) << "snapshot: " << snapshot;
    }
  };

  std::vector<std::jthread> threads;
  threads.reserve(thread_count);
  for (int id = 0; id < thread_count; ++id) {
    threads.emplace_back(writer, id);
  }
}
