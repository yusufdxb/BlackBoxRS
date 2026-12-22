// Copyright 2026 Yusuf Guenena
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
// THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
// THE SOFTWARE.

#include <gtest/gtest.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "blackbox_capture/event.hpp"
#include "blackbox_capture/recorder.hpp"
#include "mcap/reader.hpp"
#include "rcutils/logging.h"
#include "rclcpp/executors/single_threaded_executor.hpp"
#include "rclcpp/parameter.hpp"
#include "rclcpp/rclcpp.hpp"
#include "std_msgs/msg/int32.hpp"
#include "std_msgs/msg/string.hpp"

extern char ** environ;

namespace blackbox_capture
{
namespace
{

using namespace std::chrono_literals;

// Upper limit for loops that end on a condition. Reaching it is a failure, so it
// can be long: it costs no time when the condition holds.
constexpr std::chrono::milliseconds kPatience = 60s;

struct CapturedRateStatus
{
  std::string message;
  std::thread::id thread_id;
};

std::mutex g_rate_status_log_mutex;
std::vector<CapturedRateStatus> g_rate_status_logs;
std::atomic<unsigned int> g_health_status_lines{0U};

struct StatusLine
{
  int severity;
  std::string message;
};
std::vector<StatusLine> g_status_lines;

void capture_rate_status_log(
  const rcutils_log_location_t *, int severity, const char *, rcutils_time_point_value_t,
  const char * format, va_list * arguments)
{
  std::array<char, 65536> buffer{};
  va_list copy;
  va_copy(copy, *arguments);
  const int length = std::vsnprintf(buffer.data(), buffer.size(), format, copy);
  va_end(copy);
  if (length <= 0 || static_cast<std::size_t>(length) >= buffer.size()) {
    return;
  }
  const std::string message(buffer.data(), static_cast<std::size_t>(length));
  if (message.rfind("HEALTH_STATUS ", 0U) == 0U || message.rfind("FINAL_STATUS ", 0U) == 0U) {
    std::lock_guard<std::mutex> lock(g_rate_status_log_mutex);
    g_status_lines.push_back(StatusLine{severity, message});
  }
  if (message.rfind("HEALTH_STATUS ", 0U) == 0U) {
    g_health_status_lines.fetch_add(1U);
  }
  if (message.rfind("RATE_STATUS ", 0U) != 0U) {
    return;
  }
  std::lock_guard<std::mutex> lock(g_rate_status_log_mutex);
  g_rate_status_logs.push_back(CapturedRateStatus{message, std::this_thread::get_id()});
}

class ScopedRateStatusLogCapture
{
public:
  ScopedRateStatusLogCapture()
  : previous_(rcutils_logging_get_output_handler())
  {
    std::lock_guard<std::mutex> lock(g_rate_status_log_mutex);
    g_rate_status_logs.clear();
    g_status_lines.clear();
    g_health_status_lines.store(0U);
    rcutils_logging_set_output_handler(capture_rate_status_log);
  }

  ~ScopedRateStatusLogCapture() {rcutils_logging_set_output_handler(previous_);}

  std::vector<StatusLine> status_lines() const
  {
    std::lock_guard<std::mutex> lock(g_rate_status_log_mutex);
    return g_status_lines;
  }

  std::vector<CapturedRateStatus> snapshot() const
  {
    std::lock_guard<std::mutex> lock(g_rate_status_log_mutex);
    return g_rate_status_logs;
  }

private:
  rcutils_logging_output_handler_t previous_;
};

class TestDirectory
{
public:
  TestDirectory()
  {
    std::string pattern =
      (std::filesystem::temp_directory_path() / "blackbox-recorder-XXXXXX").string();
    std::vector<char> storage(pattern.begin(), pattern.end());
    storage.push_back('\0');
    char * created = ::mkdtemp(storage.data());
    if (created == nullptr) {
      throw std::runtime_error("mkdtemp failed");
    }
    path_ = created;
  }

  ~TestDirectory()
  {
    std::error_code error;
    std::filesystem::remove_all(path_, error);
  }

  const std::filesystem::path & path() const {return path_;}

private:
  std::filesystem::path path_;
};

class ScopedEnvironmentVariable
{
public:
  ScopedEnvironmentVariable(std::string name, std::string value)
  : name_(std::move(name))
  {
    const char * previous = std::getenv(name_.c_str());
    if (previous != nullptr) {
      previous_ = previous;
      had_previous_ = true;
    }
    if (::setenv(name_.c_str(), value.c_str(), 1) != 0) {
      throw std::runtime_error("setenv failed");
    }
  }

  ~ScopedEnvironmentVariable()
  {
    if (had_previous_) {
      (void)::setenv(name_.c_str(), previous_.c_str(), 1);
    } else {
      (void)::unsetenv(name_.c_str());
    }
  }

private:
  std::string name_;
  std::string previous_;
  bool had_previous_{false};
};

class ScopedDefaultSigpipeDisposition
{
public:
  ScopedDefaultSigpipeDisposition()
  {
    struct sigaction action {};
    action.sa_handler = SIG_DFL;
    (void)::sigemptyset(&action.sa_mask);
    if (::sigaction(SIGPIPE, &action, &previous_) != 0) {
      throw std::runtime_error("sigaction failed");
    }
  }

  ~ScopedDefaultSigpipeDisposition() {(void)::sigaction(SIGPIPE, &previous_, nullptr);}

private:
  struct sigaction previous_ {};
};

class ScopedFileDescriptor
{
public:
  explicit ScopedFileDescriptor(int descriptor)
  : descriptor_(descriptor) {}

  ~ScopedFileDescriptor() {close();}

  int get() const {return descriptor_;}

  void close()
  {
    if (descriptor_ >= 0) {
      (void)::close(descriptor_);
      descriptor_ = -1;
    }
  }

private:
  int descriptor_{-1};
};

std::vector<rclcpp::Parameter> minimal_parameters(const std::filesystem::path & output)
{
  return {
    {"storage.output_directory", output.string()},
    {"capture.max_topics", 8},
    {"capture.max_graph_nodes", 16},
    {"capture.topic_string_bytes", 2048},
    {"capture.max_payload_bytes", 1024},
    {"buffer.event_capacity", 64},
    {"buffer.control_reserve", 8},
    {"buffer.payload_block_size", 256},
    {"buffer.payload_block_count", 64},
    {"storage.segment_max_bytes", 65536},
    {"storage.segment_max_events", 1024},
    {"storage.segment_max_duration_sec", 0.1},
    {"storage.chunk_size_bytes", 4096},
    {"storage.retention_max_bytes", 1048576},
    {"storage.retention_max_segments", 4},
    {"storage.max_incidents", 2},
    {"status.publish_period_ms", 50},
    {"shutdown.drain_timeout_ms", 2000},
  };
}

uint64_t json_uint(const std::string & json, const std::string & field)
{
  const std::string prefix = "\"" + field + "\":";
  const std::size_t position = json.find(prefix);
  if (position == std::string::npos) {
    throw std::runtime_error("missing JSON field: " + field);
  }
  return std::stoull(json.substr(position + prefix.size()));
}

uint64_t json_last_uint(const std::string & json, const std::string & field)
{
  const std::string prefix = "\"" + field + "\":";
  const std::size_t position = json.rfind(prefix);
  if (position == std::string::npos) {
    throw std::runtime_error("missing JSON field: " + field);
  }
  return std::stoull(json.substr(position + prefix.size()));
}

uint64_t rate_message_count(const std::string & status, const std::string & topic)
{
  const std::string prefix =
    "\"topic\":\"" + topic + "\",\"message_count\":";
  const std::size_t position = status.find(prefix);
  if (position == std::string::npos) {
    return 0U;
  }
  return std::stoull(status.substr(position + prefix.size()));
}

std::set<std::string> schema_names_for_topic(
  const std::filesystem::path & root, const std::string & topic)
{
  std::set<std::string> schemas;
  for (const auto & entry : std::filesystem::recursive_directory_iterator(root)) {
    if (!entry.is_regular_file() || entry.path().extension() != ".mcap" ||
      entry.path().filename().string().find(".partial.") != std::string::npos)
    {
      continue;
    }
    mcap::McapReader reader;
    const mcap::Status open_status = reader.open(entry.path().string());
    EXPECT_TRUE(open_status.ok()) << open_status.message;
    if (!open_status.ok()) {
      continue;
    }
    for (const mcap::MessageView & view : reader.readMessages()) {
      if (view.channel != nullptr && view.channel->topic == topic && view.schema != nullptr) {
        schemas.insert(view.schema->name);
      }
    }
    reader.close();
  }
  return schemas;
}

struct ChildProcessResult
{
  int spawn_error{0};
  int wait_error{0};
  int wait_status{0};
  bool timed_out{false};

  bool succeeded() const
  {
    return spawn_error == 0 && wait_error == 0 && !timed_out &&
           WIFEXITED(wait_status) && WEXITSTATUS(wait_status) == 0;
  }
};

ChildProcessResult run_type_churn_publisher(
  const std::string & type, rclcpp::executors::SingleThreadedExecutor & executor)
{
  // A subprocess gives each publisher a fresh DDS participant. This models
  // independently restarted ROS nodes without making the publisher fixture
  // share Fast DDS topic/type state with the recorder under test.
  ChildProcessResult result;
  const std::filesystem::path helper =
    std::filesystem::canonical("/proc/self/exe").parent_path() /
    "test_type_churn_publisher";
  std::string executable = helper.string();
  std::string argument_type = type;
  std::string topic = "/type_flip";
  std::array<char *, 4> arguments{
    executable.data(), argument_type.data(), topic.data(), nullptr};
  pid_t process_id = -1;
  result.spawn_error = ::posix_spawn(
    &process_id, executable.c_str(), nullptr, nullptr, arguments.data(), environ);
  if (result.spawn_error != 0) {
    return result;
  }

  const auto deadline = std::chrono::steady_clock::now() + kPatience;
  while (std::chrono::steady_clock::now() < deadline) {
    const pid_t waited = ::waitpid(process_id, &result.wait_status, WNOHANG);
    if (waited == process_id) {
      return result;
    }
    if (waited < 0 && errno != EINTR) {
      result.wait_error = errno;
      return result;
    }
    executor.spin_some();
    std::this_thread::sleep_for(5ms);
  }

  result.timed_out = true;
  (void)::kill(process_id, SIGKILL);
  while (::waitpid(process_id, &result.wait_status, 0) < 0 && errno == EINTR) {
  }
  return result;
}

bool wait_for_no_publishers(
  const std::shared_ptr<RecorderNode> & recorder,
  rclcpp::executors::SingleThreadedExecutor & executor,
  std::chrono::milliseconds timeout)
{
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    executor.spin_some();
    if (recorder->get_publishers_info_by_topic("/type_flip").empty()) {
      return true;
    }
    std::this_thread::sleep_for(5ms);
  }
  return false;
}

class RecorderNodeTest : public ::testing::Test
{
protected:
  static void SetUpTestSuite()
  {
    int argc = 0;
    char ** argv = nullptr;
    rclcpp::init(argc, argv);
  }

  static void TearDownTestSuite()
  {
    rclcpp::shutdown();
  }
};

TEST_F(RecorderNodeTest, GracefulDrainPublishesAuthoritativeStoppedState)
{
  TestDirectory directory;
  rclcpp::NodeOptions options;
  options.parameter_overrides(minimal_parameters(directory.path()));
  auto node = std::make_shared<RecorderNode>(options);

  EXPECT_TRUE(node->drain_and_stop(kPatience));
  const std::string status = node->status_json();
  EXPECT_NE(status.find("\"state\":\"STOPPED_CLEAN\""), std::string::npos);
  EXPECT_NE(status.find("\"durable\":"), std::string::npos);
  EXPECT_NE(status.find("\"accepting\":false"), std::string::npos);
  EXPECT_NE(status.find("\"writer_alive\":false"), std::string::npos);
  EXPECT_NE(status.find("\"writer_faulted\":false"), std::string::npos);
  EXPECT_EQ(node->get_parameter("status.rate_summary_period_ms").as_int(), 0);

  for (const auto & entry : std::filesystem::recursive_directory_iterator(directory.path())) {
    EXPECT_NE(entry.path().extension(), ".partial");
  }
}

TEST_F(RecorderNodeTest, RuntimeStorageFailureStopsAdmissionAndForcesIncompleteDrain)
{
  TestDirectory directory;
  auto parameters = minimal_parameters(directory.path());
  parameters.emplace_back("storage.failure_injection_fail_after_bytes", 64);
  parameters.emplace_back("storage.flush_period_ms", 10);
  parameters.emplace_back("capture.max_payload_bytes", 4096);
  rclcpp::NodeOptions options;
  options.parameter_overrides(parameters);
  auto node = std::make_shared<RecorderNode>(options);
  rclcpp::executors::SingleThreadedExecutor executor;
  executor.add_node(node);

  const auto deadline = std::chrono::steady_clock::now() + kPatience;
  std::string status;
  do {
    executor.spin_some();
    status = node->status_json();
    // The state is latched last, after admission closed and the fault flag.
    if (status.find("\"state\":\"STORAGE_FAULT\"") != std::string::npos) {
      break;
    }
    std::this_thread::sleep_for(10ms);
  } while (std::chrono::steady_clock::now() < deadline);

  EXPECT_NE(status.find("\"state\":\"STORAGE_FAULT\""), std::string::npos);
  EXPECT_NE(status.find("\"accepting\":false"), std::string::npos);
  EXPECT_NE(status.find("\"writer_faulted\":true"), std::string::npos);
  EXPECT_NE(status.find("\"writer_alive\":true"), std::string::npos);
  executor.remove_node(node);
  EXPECT_FALSE(node->drain_and_stop(kPatience));
  status = node->status_json();
  EXPECT_NE(status.find("\"state\":\"STOPPED_INCOMPLETE\""), std::string::npos);
  EXPECT_NE(status.find("\"writer_alive\":false"), std::string::npos);
}

TEST_F(RecorderNodeTest, CallbackBeginningAfterStopIsSequencedAndAccounted)
{
  TestDirectory directory;
  auto publisher_node = std::make_shared<rclcpp::Node>("cutoff_test_publisher");
  auto publisher = publisher_node->create_publisher<std_msgs::msg::String>("/cutoff_test", 10);
  auto parameters = minimal_parameters(directory.path());
  parameters.emplace_back("capture.topics", std::vector<std::string>{"/cutoff_test"});
  parameters.emplace_back("capture.discovery_period_ms", 10);
  rclcpp::NodeOptions options;
  options.parameter_overrides(parameters);
  auto recorder = std::make_shared<RecorderNode>(options);

  rclcpp::executors::SingleThreadedExecutor executor;
  executor.add_node(publisher_node);
  executor.add_node(recorder);
  const auto discovery_deadline = std::chrono::steady_clock::now() + kPatience;
  while (publisher->get_subscription_count() == 0U &&
    std::chrono::steady_clock::now() < discovery_deadline)
  {
    executor.spin_some();
    std::this_thread::sleep_for(10ms);
  }
  ASSERT_GT(publisher->get_subscription_count(), 0U);

  const std::string before = recorder->status_json();
  const uint64_t received_before = json_uint(before, "received");
  const uint64_t dropped_before = json_uint(before, "dropped");
  const uint64_t sequence_before = json_last_uint(before, "last_sequence");
  recorder->request_stop();
  std_msgs::msg::String message;
  message.data = "callback after admission closed";
  publisher->publish(message);

  std::string after;
  const std::string cutoff_drop =
    "\"topic\":\"/cutoff_test\",\"reason\":" +
    std::to_string(static_cast<uint16_t>(DropReason::kShutdownCutoff)) +
    ",\"count\":1";
  const auto callback_deadline = std::chrono::steady_clock::now() + kPatience;
  do {
    executor.spin_some();
    after = recorder->status_json();
    if (after.find(cutoff_drop) != std::string::npos) {
      break;
    }
    std::this_thread::sleep_for(10ms);
  } while (std::chrono::steady_clock::now() < callback_deadline);

  ASSERT_NE(after.find(cutoff_drop), std::string::npos);
  EXPECT_GE(json_uint(after, "received"), received_before + 1U);
  EXPECT_GE(json_uint(after, "dropped"), dropped_before + 1U);
  EXPECT_GE(json_last_uint(after, "last_sequence"), sequence_before + 1U);
  EXPECT_EQ(json_last_uint(after, "last_sequence"), json_uint(after, "received"));

  executor.remove_node(recorder);
  executor.remove_node(publisher_node);
  ASSERT_TRUE(recorder->drain_and_stop(kPatience));
  const std::string final_status = recorder->status_json();
  EXPECT_NE(final_status.find(cutoff_drop), std::string::npos);
  EXPECT_EQ(json_last_uint(final_status, "last_sequence"), json_uint(final_status, "received"));
  EXPECT_EQ(
    json_uint(final_status, "received"),
    json_uint(final_status, "admitted") + json_uint(final_status, "dropped"));
  EXPECT_EQ(json_uint(final_status, "committed"), json_uint(final_status, "admitted"));
  EXPECT_EQ(json_uint(final_status, "durable"), json_uint(final_status, "committed"));
}

TEST_F(RecorderNodeTest, PeriodicRateStatusReportsExactCallbackCountsOffTheIngestThread)
{
  ScopedRateStatusLogCapture capture;
  TestDirectory directory;
  auto publisher_node = std::make_shared<rclcpp::Node>("rate_status_test_publisher");
  auto publisher =
    publisher_node->create_publisher<std_msgs::msg::String>("/rate_status_test", 10);
  auto parameters = minimal_parameters(directory.path());
  parameters.emplace_back(
    "capture.topics", std::vector<std::string>{"/rate_status_test"});
  parameters.emplace_back("capture.discovery_period_ms", 10);
  parameters.emplace_back("status.rate_summary_period_ms", 200);
  rclcpp::NodeOptions options;
  options.parameter_overrides(parameters);
  auto recorder = std::make_shared<RecorderNode>(options);

  rclcpp::executors::SingleThreadedExecutor executor;
  executor.add_node(publisher_node);
  executor.add_node(recorder);
  const auto discovery_deadline = std::chrono::steady_clock::now() + kPatience;
  while (publisher->get_subscription_count() == 0U &&
    std::chrono::steady_clock::now() < discovery_deadline)
  {
    executor.spin_some();
    std::this_thread::sleep_for(10ms);
  }
  ASSERT_GT(publisher->get_subscription_count(), 0U);

  constexpr uint64_t kMessages = 7U;
  std_msgs::msg::String message;
  message.data = "rate sample";
  for (uint64_t index = 0U; index < kMessages; ++index) {
    publisher->publish(message);
  }

  uint64_t reported = 0U;
  std::vector<CapturedRateStatus> logs;
  const auto report_deadline = std::chrono::steady_clock::now() + kPatience;
  while (reported < kMessages && std::chrono::steady_clock::now() < report_deadline) {
    executor.spin_some();
    std::this_thread::sleep_for(10ms);
    logs = capture.snapshot();
    reported = 0U;
    for (const CapturedRateStatus & log : logs) {
      reported += rate_message_count(log.message, "/rate_status_test");
    }
  }

  ASSERT_EQ(reported, kMessages);
  ASSERT_FALSE(logs.empty());
  const std::thread::id executor_thread = std::this_thread::get_id();
  bool found_topic = false;
  for (const CapturedRateStatus & log : logs) {
    if (rate_message_count(log.message, "/rate_status_test") == 0U) {
      continue;
    }
    found_topic = true;
    EXPECT_NE(log.thread_id, executor_thread);
    EXPECT_NE(
      log.message.find(
        "RATE_STATUS {\"schema_version\":"
        "\"blackboxrs.capture_rate_status.v1\""),
      std::string::npos);
    EXPECT_NE(log.message.find("\"session_id\":"), std::string::npos);
    EXPECT_NE(log.message.find("\"batch_index\":0"), std::string::npos);
    EXPECT_NE(log.message.find("\"batch_count\":1"), std::string::npos);
    EXPECT_NE(log.message.find("\"topics_truncated\":false"), std::string::npos);
    EXPECT_NE(log.message.find("\"frequency_hz\":"), std::string::npos);
    EXPECT_NE(log.message.find("\"interval_ms\":"), std::string::npos);
    const uint64_t start_ns = json_uint(log.message, "window_start_monotonic_ns");
    const uint64_t end_ns = json_uint(log.message, "window_end_monotonic_ns");
    EXPECT_LT(start_ns, end_ns);
  }
  EXPECT_TRUE(found_topic);
  EXPECT_EQ(json_uint(recorder->status_json(), "rate_status_failures"), 0U);
  EXPECT_NE(recorder->status_json().find("\"rate_status_alive\":true"), std::string::npos);

  executor.remove_node(recorder);
  executor.remove_node(publisher_node);
  EXPECT_TRUE(recorder->drain_and_stop(kPatience));
  EXPECT_NE(recorder->status_json().find("\"rate_status_alive\":false"), std::string::npos);
}

TEST_F(RecorderNodeTest, PeriodicRateStatusEmitsHeartbeatWithoutTopicArrivals)
{
  ScopedRateStatusLogCapture capture;
  TestDirectory directory;
  auto parameters = minimal_parameters(directory.path());
  parameters.emplace_back(
    "capture.topics", std::vector<std::string>{"/rate_status_silent_topic"});
  parameters.emplace_back("status.rate_summary_period_ms", 50);
  rclcpp::NodeOptions options;
  options.parameter_overrides(parameters);
  auto recorder = std::make_shared<RecorderNode>(options);

  std::vector<CapturedRateStatus> logs;
  const auto deadline = std::chrono::steady_clock::now() + kPatience;
  while (logs.empty() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(10ms);
    logs = capture.snapshot();
  }

  ASSERT_FALSE(logs.empty());
  EXPECT_NE(logs.front().message.find("\"batch_count\":1"), std::string::npos);
  EXPECT_NE(logs.front().message.find("\"coverage_complete\":true"), std::string::npos);
  EXPECT_NE(
    logs.front().message.find("\"topic_coverage_truncated\":false"),
    std::string::npos);
  EXPECT_EQ(json_uint(logs.front().message, "graph_coverage_faults"), 0U);
  EXPECT_EQ(json_uint(logs.front().message, "graph_snapshot_failures"), 0U);
  EXPECT_EQ(json_uint(logs.front().message, "endpoint_query_failures"), 0U);
  EXPECT_EQ(json_uint(logs.front().message, "subscription_failures"), 0U);
  EXPECT_EQ(json_uint(logs.front().message, "ambiguous_topic_types"), 0U);
  EXPECT_NE(logs.front().message.find("\"topics\":[]"), std::string::npos);
  EXPECT_TRUE(recorder->drain_and_stop(kPatience));
}

TEST_F(RecorderNodeTest, DedicatedRatePipeReaderLossDoesNotTerminateRecorder)
{
  TestDirectory directory;
  const std::filesystem::path fifo_path = directory.path() / "rate_status.fifo";
  ASSERT_EQ(::mkfifo(fifo_path.c_str(), 0600), 0);
  ScopedEnvironmentVariable rate_pipe("BLACKBOXRS_RATE_STATUS_PIPE", fifo_path.string());
  ScopedDefaultSigpipeDisposition default_sigpipe;
  ScopedFileDescriptor reader(::open(fifo_path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
  ASSERT_GE(reader.get(), 0);

  auto parameters = minimal_parameters(directory.path() / "capture");
  parameters.emplace_back(
    "capture.topics", std::vector<std::string>{"/rate_status_pipe_loss"});
  parameters.emplace_back("status.rate_summary_period_ms", 50);
  rclcpp::NodeOptions options;
  options.parameter_overrides(parameters);
  auto recorder = std::make_shared<RecorderNode>(options);

  std::string received;
  std::array<char, 4096> buffer{};
  const auto heartbeat_deadline = std::chrono::steady_clock::now() + kPatience;
  while (received.find('\n') == std::string::npos &&
    std::chrono::steady_clock::now() < heartbeat_deadline)
  {
    const ssize_t count = ::read(reader.get(), buffer.data(), buffer.size());
    if (count > 0) {
      received.append(buffer.data(), static_cast<std::size_t>(count));
    } else if (count < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
      FAIL() << "rate FIFO read failed with errno " << errno;
    }
    std::this_thread::sleep_for(5ms);
  }
  ASSERT_NE(received.find("RATE_STATUS "), std::string::npos);
  reader.close();

  std::string status;
  const auto failure_deadline = std::chrono::steady_clock::now() + kPatience;
  do {
    status = recorder->status_json();
    if (status.find("\"rate_status_alive\":false") != std::string::npos) {
      break;
    }
    std::this_thread::sleep_for(5ms);
  } while (std::chrono::steady_clock::now() < failure_deadline);
  // The counter is set before the flag but read before it: read both again.
  status = recorder->status_json();

  EXPECT_NE(status.find("\"rate_status_alive\":false"), std::string::npos);
  EXPECT_EQ(json_uint(status, "rate_status_failures"), 1U);
  EXPECT_TRUE(recorder->drain_and_stop(kPatience));
  EXPECT_NE(recorder->status_json().find("\"state\":\"STOPPED_CLEAN\""), std::string::npos);
}

TEST_F(RecorderNodeTest, RateStatusReportsDiscoverAllCoverageTruncation)
{
  ScopedRateStatusLogCapture capture;
  TestDirectory directory;
  auto publisher_node = std::make_shared<rclcpp::Node>("rate_coverage_test_publisher");
  auto publisher_one =
    publisher_node->create_publisher<std_msgs::msg::String>("/rate_coverage_one", 10);
  auto publisher_two =
    publisher_node->create_publisher<std_msgs::msg::String>("/rate_coverage_two", 10);
  ASSERT_NE(publisher_one, nullptr);
  ASSERT_NE(publisher_two, nullptr);

  auto parameters = minimal_parameters(directory.path());
  for (rclcpp::Parameter & parameter : parameters) {
    if (parameter.get_name() == "capture.max_topics") {
      parameter = rclcpp::Parameter("capture.max_topics", 1);
    }
  }
  parameters.emplace_back("capture.discover_all", true);
  parameters.emplace_back("capture.discovery_period_ms", 10);
  parameters.emplace_back("status.rate_summary_period_ms", 50);
  rclcpp::NodeOptions options;
  options.parameter_overrides(parameters);
  auto recorder = std::make_shared<RecorderNode>(options);

  rclcpp::executors::SingleThreadedExecutor executor;
  executor.add_node(publisher_node);
  executor.add_node(recorder);
  std::string incomplete_status;
  const auto deadline = std::chrono::steady_clock::now() + kPatience;
  while (incomplete_status.empty() && std::chrono::steady_clock::now() < deadline) {
    executor.spin_some();
    for (const CapturedRateStatus & log : capture.snapshot()) {
      if (log.message.find("\"coverage_complete\":false") != std::string::npos) {
        incomplete_status = log.message;
        break;
      }
    }
    std::this_thread::sleep_for(5ms);
  }

  ASSERT_FALSE(incomplete_status.empty());
  EXPECT_NE(
    incomplete_status.find("\"topic_coverage_truncated\":true"),
    std::string::npos);
  EXPECT_EQ(json_uint(incomplete_status, "graph_coverage_faults"), 0U);
  EXPECT_EQ(json_uint(incomplete_status, "graph_snapshot_failures"), 0U);
  EXPECT_EQ(json_uint(incomplete_status, "endpoint_query_failures"), 0U);
  EXPECT_EQ(json_uint(incomplete_status, "subscription_failures"), 0U);
  EXPECT_EQ(json_uint(incomplete_status, "ambiguous_topic_types"), 0U);

  executor.remove_node(recorder);
  executor.remove_node(publisher_node);
  EXPECT_TRUE(recorder->drain_and_stop(kPatience));
}

TEST_F(RecorderNodeTest, OversizedArrivalsStillSatisfyHeartbeatAtCallbackReceipt)
{
  TestDirectory directory;
  auto publisher_node = std::make_shared<rclcpp::Node>("oversize_test_publisher");
  auto publisher = publisher_node->create_publisher<std_msgs::msg::String>("/oversize_test", 10);
  auto parameters = minimal_parameters(directory.path());
  parameters.emplace_back("capture.topics", std::vector<std::string>{"/oversize_test"});
  parameters.emplace_back("capture.discovery_period_ms", 10);
  // No other trigger may open an incident, so the buffer cannot fill up.
  parameters.emplace_back("trigger.dead_topic_timeout_sec", 3.0);
  for (auto & parameter : parameters) {
    if (parameter.get_name() == "buffer.event_capacity" ||
      parameter.get_name() == "buffer.payload_block_count")
    {
      parameter = rclcpp::Parameter(parameter.get_name(), 4096);
    }
  }
  rclcpp::NodeOptions options;
  options.parameter_overrides(parameters);
  auto recorder = std::make_shared<RecorderNode>(options);

  rclcpp::executors::SingleThreadedExecutor executor;
  executor.add_node(publisher_node);
  executor.add_node(recorder);
  const auto discovery_deadline = std::chrono::steady_clock::now() + kPatience;
  while (publisher->get_subscription_count() == 0U &&
    std::chrono::steady_clock::now() < discovery_deadline)
  {
    executor.spin_some();
    std::this_thread::sleep_for(10ms);
  }
  ASSERT_GT(publisher->get_subscription_count(), 0U);

  std_msgs::msg::String message;
  message.data.assign(2048U, 'x');
  // Longer than the timeout, with every gap shorter than it.
  const auto start = std::chrono::steady_clock::now();
  auto last = start;
  std::chrono::steady_clock::duration longest_gap{0};
  while (last - start < 4s) {
    publisher->publish(message);
    executor.spin_some();
    std::this_thread::sleep_for(10ms);
    const auto now = std::chrono::steady_clock::now();
    longest_gap = std::max(longest_gap, now - last);
    last = now;
  }
  ASSERT_LT(longest_gap, 3s) << "the machine stalled, the topic really was silent";
  const std::string status = recorder->status_json();
  EXPECT_NE(status.find("\"reason\":3"), std::string::npos);

  executor.remove_node(recorder);
  executor.remove_node(publisher_node);
  EXPECT_TRUE(recorder->drain_and_stop(kPatience));
  for (const auto & entry : std::filesystem::recursive_directory_iterator(directory.path())) {
    EXPECT_NE(entry.path().filename().string().rfind("incident_", 0U), 0U) << entry.path();
  }
}

TEST_F(RecorderNodeTest, OversizedCriticalTopicAlertsOnceAMinute)
{
  TestDirectory directory;
  auto publisher_node = std::make_shared<rclcpp::Node>("oversize_test_publisher");
  auto publisher = publisher_node->create_publisher<std_msgs::msg::String>("/oversize_test", 10);
  auto parameters = minimal_parameters(directory.path());
  parameters.emplace_back("capture.topics", std::vector<std::string>{"/oversize_test"});
  parameters.emplace_back(
    "capture.priority_tier_0", std::vector<std::string>{"/oversize_test"});
  parameters.emplace_back("capture.discovery_period_ms", 10);
  parameters.emplace_back("trigger.dead_topic_timeout_sec", 0.3);
  rclcpp::NodeOptions options;
  options.parameter_overrides(parameters);
  auto recorder = std::make_shared<RecorderNode>(options);

  rclcpp::executors::SingleThreadedExecutor executor;
  executor.add_node(publisher_node);
  executor.add_node(recorder);
  const auto discovery_deadline = std::chrono::steady_clock::now() + kPatience;
  while (publisher->get_subscription_count() == 0U &&
    std::chrono::steady_clock::now() < discovery_deadline)
  {
    executor.spin_some();
    std::this_thread::sleep_for(10ms);
  }
  ASSERT_GT(publisher->get_subscription_count(), 0U);

  // Each loss is its own episode: wait for it, then for the state to recover.
  // The tick that restores NORMAL has sent any pending alert before.
  {
    ScopedRateStatusLogCapture capture;
    std_msgs::msg::String message;
    message.data.assign(2048U, 'x');
    const auto spin_until = [&](const std::string & text) {
        const auto deadline = std::chrono::steady_clock::now() + kPatience;
        while (recorder->status_json().find(text) == std::string::npos) {
          ASSERT_LT(std::chrono::steady_clock::now(), deadline) << text;
          executor.spin_some();
          std::this_thread::sleep_for(1ms);
        }
      };
    for (int index = 1; index <= 5; ++index) {
      publisher->publish(message);
      spin_until("\"critical_dropped\":" + std::to_string(index) + ",");
      spin_until("\"state\":\"NORMAL\"");
    }
    EXPECT_EQ(g_health_status_lines.load(), 1U);
  }
  EXPECT_EQ(json_uint(recorder->status_json(), "critical_dropped"), 5U);
  executor.remove_node(recorder);
  executor.remove_node(publisher_node);
  EXPECT_TRUE(recorder->drain_and_stop(kPatience));
}

// Every tier 0 loss the per-topic ledger holds, whatever the reason.
uint64_t ledger_drops(const std::string & status, const std::string & topic)
{
  const std::string prefix = "\"topic\":\"" + topic + "\",\"reason\":";
  uint64_t total = 0U;
  for (std::size_t at = status.find(prefix); at != std::string::npos;
    at = status.find(prefix, at + 1U))
  {
    total += json_uint(status.substr(at), "count");
  }
  return total;
}

struct PressureCase
{
  std::string critical_topic;
  // Called after every round with the current status; true ends the pressure.
  std::function<bool(const std::string &)> done;
  std::chrono::milliseconds drain{0};
  int write_delay_ms{40};
  int64_t fail_after_bytes{-1};
};

// 1 MB messages on one topic and small ones on another, with a slow writer.
// 16 MB of payload blocks fill long before the 4096 descriptors do. Returns the
// final status. With the large topic on tier 0 only a loss raises a trigger.
std::string run_large_payload_pressure(
  const std::filesystem::path & directory, const PressureCase & pressure)
{
  auto publisher_node = std::make_shared<rclcpp::Node>("pressure_test_publisher");
  auto image = publisher_node->create_publisher<std_msgs::msg::String>("/pressure_image", 10);
  auto command = publisher_node->create_publisher<std_msgs::msg::String>("/pressure_cmd", 100);
  auto parameters = minimal_parameters(directory);
  for (auto & parameter : parameters) {
    if (parameter.get_name() == "capture.max_payload_bytes") {
      parameter = rclcpp::Parameter("capture.max_payload_bytes", 2097152);
    } else if (parameter.get_name() == "buffer.event_capacity") {
      parameter = rclcpp::Parameter("buffer.event_capacity", 4096);
    } else if (parameter.get_name() == "buffer.payload_block_size") {
      parameter = rclcpp::Parameter("buffer.payload_block_size", 4096);
    } else if (parameter.get_name() == "buffer.payload_block_count") {
      parameter = rclcpp::Parameter("buffer.payload_block_count", 4096);
    } else if (parameter.get_name() == "storage.segment_max_bytes") {
      parameter = rclcpp::Parameter("storage.segment_max_bytes", 67108864);
    } else if (parameter.get_name() == "storage.retention_max_bytes") {
      parameter = rclcpp::Parameter("storage.retention_max_bytes", 268435456);
    } else if (parameter.get_name() == "storage.segment_max_duration_sec") {
      parameter = rclcpp::Parameter("storage.segment_max_duration_sec", 600.0);
    }
  }
  parameters.emplace_back(
    "capture.topics", std::vector<std::string>{"/pressure_image", "/pressure_cmd"});
  parameters.emplace_back(
    "capture.priority_tier_0", std::vector<std::string>{pressure.critical_topic});
  parameters.emplace_back("capture.discovery_period_ms", 10);
  parameters.emplace_back("trigger.dead_topic_timeout_sec", 600.0);
  parameters.emplace_back("storage.failure_injection_delay_ms", pressure.write_delay_ms);
  if (pressure.critical_topic == "/pressure_image") {
    parameters.emplace_back("buffer.high_watermark_ratio", 0.999);
  }
  parameters.emplace_back(
    "storage.failure_injection_fail_after_bytes", pressure.fail_after_bytes);
  rclcpp::NodeOptions options;
  options.parameter_overrides(parameters);
  auto recorder = std::make_shared<RecorderNode>(options);

  rclcpp::executors::SingleThreadedExecutor executor;
  executor.add_node(publisher_node);
  executor.add_node(recorder);
  const auto discovery_deadline = std::chrono::steady_clock::now() + kPatience;
  while ((image->get_subscription_count() == 0U || command->get_subscription_count() == 0U) &&
    std::chrono::steady_clock::now() < discovery_deadline)
  {
    executor.spin_some();
    std::this_thread::sleep_for(10ms);
  }
  EXPECT_GT(image->get_subscription_count(), 0U);
  EXPECT_GT(command->get_subscription_count(), 0U);

  std_msgs::msg::String large;
  large.data.assign(1048576U, 'x');
  std_msgs::msg::String small;
  small.data.assign(48U, 'c');
  const auto deadline = std::chrono::steady_clock::now() + kPatience;
  bool done = false;
  while (!done && std::chrono::steady_clock::now() < deadline) {
    image->publish(large);
    command->publish(small);
    executor.spin_some();
    done = pressure.done(recorder->status_json());
    std::this_thread::sleep_for(5ms);
  }
  EXPECT_TRUE(done) << recorder->status_json();
  executor.remove_node(recorder);
  executor.remove_node(publisher_node);
  (void)recorder->drain_and_stop(pressure.drain);
  return recorder->status_json();
}

bool critical_loss(const std::string & status)
{
  return json_uint(status, "critical_dropped") > 0U;
}

std::string reason_field(DropReason reason)
{
  return "\"reason\":" + std::to_string(static_cast<unsigned int>(reason));
}

TEST_F(RecorderNodeTest, LargePayloadsAreShedBeforeTheyCostCriticalMessages)
{
  TestDirectory directory;
  std::string worst;
  unsigned int rounds_after_shedding = 0U;
  bool saw_shedding = false;
  PressureCase pressure;
  pressure.critical_topic = "/pressure_cmd";
  pressure.done = [&](const std::string & status) {
      worst = status;
      saw_shedding = saw_shedding ||
        status.find("\"state\":\"SHEDDING\"") != std::string::npos;
      if (status.find(reason_field(DropReason::kLowPriorityShed)) != std::string::npos) {
        ++rounds_after_shedding;
      }
      return rounds_after_shedding == 100U;
    };
  const std::string final_status = run_large_payload_pressure(directory.path(), pressure);
  EXPECT_TRUE(saw_shedding);
  EXPECT_EQ(worst.find(reason_field(DropReason::kPayloadExhausted)), std::string::npos) << worst;
  EXPECT_EQ(json_uint(worst, "critical_dropped"), 0U);
  // Far from descriptor exhaustion, so queue depth alone would not have acted.
  EXPECT_LT(json_uint(worst, "queue_peak"), 4096U * 8U / 10U);
  // Without drain time the backlog is cut off: that loss is tier 0 loss too.
  EXPECT_NE(final_status.find(reason_field(DropReason::kShutdownCutoff)), std::string::npos);
  EXPECT_GT(json_uint(final_status, "critical_dropped"), 0U);
  EXPECT_EQ(
    json_uint(final_status, "critical_dropped"), ledger_drops(final_status, "/pressure_cmd"));
}

TEST_F(RecorderNodeTest, StorageFaultWhileRunningAnnouncesCriticalLoss)
{
  TestDirectory directory;
  PressureCase pressure;
  pressure.critical_topic = "/pressure_cmd";
  pressure.fail_after_bytes = 4194304;
  // Keep running until both are announced; the trigger tick sends the second.
  pressure.done = [](const std::string &) {return g_health_status_lines.load() >= 2U;};
  ScopedRateStatusLogCapture capture;
  const std::string final_status = run_large_payload_pressure(directory.path(), pressure);
  EXPECT_NE(final_status.find(reason_field(DropReason::kStorageFault)), std::string::npos);
  EXPECT_GT(json_uint(final_status, "critical_dropped"), 0U);
  EXPECT_EQ(
    json_uint(final_status, "critical_dropped"), ledger_drops(final_status, "/pressure_cmd"));
  const std::vector<StatusLine> lines = capture.status_lines();
  ASSERT_EQ(lines.size(), 3U);  // The fault, the tier 0 loss, the final status.
  EXPECT_NE(lines[0].message.find("\"state\":\"STORAGE_FAULT\""), std::string::npos);
  EXPECT_TRUE(critical_loss(lines[1].message)) << lines[1].message;
  EXPECT_EQ(lines[2].message.rfind("FINAL_STATUS ", 0U), 0U);
}

TEST_F(RecorderNodeTest, StorageFaultDuringTheDrainAnnouncesCriticalLossAtTheEnd)
{
  TestDirectory directory;
  PressureCase pressure;
  pressure.critical_topic = "/pressure_cmd";
  // Stop with 13 MB queued and time to drain; the disk fails 8 MB into it. The
  // trigger tick no longer runs then, so the final status must carry the loss.
  pressure.fail_after_bytes = 8388608;
  pressure.write_delay_ms = 200;
  pressure.drain = kPatience;
  pressure.done = [](const std::string & status) {
      EXPECT_NE(status.find("\"writer_faulted\":false"), std::string::npos);
      return status.find(reason_field(DropReason::kLowPriorityShed)) != std::string::npos;
    };
  ScopedRateStatusLogCapture capture;
  const std::string final_status = run_large_payload_pressure(directory.path(), pressure);
  EXPECT_GT(json_uint(final_status, "critical_dropped"), 0U);
  const std::vector<StatusLine> lines = capture.status_lines();
  ASSERT_EQ(lines.size(), 2U);  // The fault, the final status.
  EXPECT_NE(lines[0].message.find("\"state\":\"STORAGE_FAULT\""), std::string::npos);
  EXPECT_EQ(lines[1].message.rfind("FINAL_STATUS ", 0U), 0U);
  EXPECT_EQ(lines[1].severity, RCUTILS_LOG_SEVERITY_ERROR);
  EXPECT_EQ(
    json_uint(lines[1].message, "critical_dropped"),
    ledger_drops(final_status, "/pressure_cmd"));
}

TEST_F(RecorderNodeTest, CriticalDropChangesStateAndRaisesATrigger)
{
  TestDirectory directory;
  uint64_t lost = 0U;
  std::string previous_state;
  PressureCase pressure;
  // The large topic itself is tier 0, so the reserve cannot save it.
  pressure.critical_topic = "/pressure_image";
  pressure.done = [&](const std::string & status) {
      const std::string field = "\"state\":\"";
      const std::size_t at = status.find(field) + field.size();
      const std::string state = status.substr(at, status.find('"', at) - at);
      const uint64_t now_lost = json_uint(status, "critical_dropped");
      if (now_lost > lost) {
        // Ticks run before callbacks, so none can have cleared this loss yet.
        EXPECT_EQ(state, "SHEDDING") << status;
      }
      // Only a tick ends the loss state, and it goes to NORMAL.
      EXPECT_FALSE(previous_state == "SHEDDING" && state == "HIGH_WATERMARK") << status;
      lost = now_lost;
      previous_state = state;
      return lost >= 50U;
    };
  const std::string final_status = run_large_payload_pressure(directory.path(), pressure);
  EXPECT_GE(json_uint(final_status, "critical_dropped"), 50U);
  bool incident = false;
  for (const auto & entry : std::filesystem::recursive_directory_iterator(directory.path())) {
    incident = incident || entry.path().filename().string().rfind("incident_", 0U) == 0U;
  }
  EXPECT_TRUE(incident) << final_status;
}

TEST_F(RecorderNodeTest, TriggerBehindTheBacklogStillGetsItsIncidentAtShutdown)
{
  TestDirectory directory;
  // About 16 MB are queued ahead of the trigger and there is no drain time, so
  // the writer can never reach it by itself.
  PressureCase pressure;
  pressure.critical_topic = "/pressure_image";
  pressure.write_delay_ms = 100;
  pressure.done = critical_loss;
  const std::string final_status = run_large_payload_pressure(directory.path(), pressure);
  ASSERT_GT(json_uint(final_status, "critical_dropped"), 0U);
  EXPECT_NE(
    final_status.find(reason_field(DropReason::kShutdownCutoff)), std::string::npos)
    << "nothing was cut off, so the case was not exercised";
  EXPECT_NE(final_status.find("STOPPED_INCOMPLETE"), std::string::npos);
  unsigned int manifests = 0U;
  for (const auto & entry : std::filesystem::recursive_directory_iterator(directory.path())) {
    if (entry.path().filename() == "capture.json" &&
      entry.path().parent_path().filename().string().rfind("incident_", 0U) == 0U)
    {
      std::ifstream stream(entry.path());
      const std::string manifest(
        (std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
      EXPECT_GT(json_uint(manifest, "window_event_count"), 0U) << manifest;
      EXPECT_NE(manifest.find("\"post_window_elapsed\":false"), std::string::npos);
      ++manifests;
    }
  }
  EXPECT_EQ(manifests, 1U) << final_status;
  EXPECT_EQ(json_uint(final_status, "trigger_intent_lost"), 0U);
  EXPECT_EQ(json_uint(final_status, "incident_manifest_errors"), 0U);
}

TEST_F(RecorderNodeTest, TriggerThatCannotBeSavedIsReportedAsLost)
{
  TestDirectory directory;
  // The disk fails at 8 MB, with the trigger still about 8 MB further back.
  PressureCase pressure;
  pressure.critical_topic = "/pressure_image";
  pressure.write_delay_ms = 200;
  pressure.fail_after_bytes = 8388608;
  pressure.drain = kPatience;
  pressure.done = [](const std::string & status) {
      EXPECT_NE(status.find("\"writer_faulted\":false"), std::string::npos);
      return critical_loss(status);
    };
  const std::string final_status = run_large_payload_pressure(directory.path(), pressure);
  ASSERT_GT(json_uint(final_status, "critical_dropped"), 0U);
  EXPECT_NE(final_status.find("STOPPED_INCOMPLETE"), std::string::npos);
  EXPECT_NE(final_status.find("\"writer_faulted\":true"), std::string::npos);
  EXPECT_EQ(json_uint(final_status, "trigger_intent_lost"), 1U) << final_status;
}

// A recorder and a publisher on one executor, for shutdown and crash cases.
// Every step waits for a state, and each case depends only on event order.
class CutoffRig
{
public:
  explicit CutoffRig(std::vector<rclcpp::Parameter> overrides, bool subscribed = true)
  {
    std::vector<rclcpp::Parameter> parameters = minimal_parameters(directory_.path());
    const std::vector<rclcpp::Parameter> common{
      {"capture.topics", std::vector<std::string>{"/cutoff"}},
      {"capture.priority_tier_0", std::vector<std::string>{"/cutoff"}},
      {"capture.discovery_period_ms", 10},
      {"capture.max_payload_bytes", 2097152},
      {"buffer.event_capacity", 4096},
      {"buffer.payload_block_size", 4096},
      {"buffer.payload_block_count", 4096},
      {"storage.segment_max_bytes", 67108864},
      {"storage.segment_max_duration_sec", 600.0},
      {"storage.retention_max_bytes", 268435456},
      {"storage.retention_max_segments", 64},
      {"storage.max_incidents", 8},
      // Neither silence nor the buffer warning may add a trigger by itself.
      {"trigger.dead_topic_timeout_sec", 600.0},
      {"buffer.high_watermark_ratio", 0.999}};
    for (const auto & list : {common, overrides}) {
      for (const rclcpp::Parameter & parameter : list) {
        const auto same = std::find_if(
          parameters.begin(), parameters.end(), [&](const rclcpp::Parameter & other) {
            return other.get_name() == parameter.get_name();
          });
        if (same == parameters.end()) {
          parameters.push_back(parameter);
        } else {
          *same = parameter;
        }
      }
    }
    publisher_node_ = std::make_shared<rclcpp::Node>("cutoff_publisher");
    publisher_ = publisher_node_->create_publisher<std_msgs::msg::String>("/cutoff", 100);
    rclcpp::NodeOptions options;
    options.parameter_overrides(parameters);
    recorder_ = std::make_shared<RecorderNode>(options);
    executor_.add_node(publisher_node_);
    executor_.add_node(recorder_);
    if (subscribed) {
      EXPECT_TRUE(wait([this]() {return publisher_->get_subscription_count() > 0U;}));
    }
  }

  bool wait(const std::function<bool()> & condition, bool spin = true)
  {
    const auto limit = std::chrono::steady_clock::now() + kPatience;
    while (!condition()) {
      if (std::chrono::steady_clock::now() > limit) {
        return false;
      }
      if (spin) {
        executor_.spin_some();
      }
      std::this_thread::sleep_for(1ms);
    }
    return true;
  }

  void publish(std::size_t bytes)
  {
    std_msgs::msg::String message;
    message.data.assign(bytes, 'x');
    publisher_->publish(message);
  }

  // One message above the size limit: a tier 0 loss without any backlog. Its
  // alert is the first trigger. Returns with the incident open and the alert
  // episode over, so that a later loss raises a second one.
  void open_incident_by_oversized_message()
  {
    publish(3U * 1048576U);
    EXPECT_TRUE(wait([this]() {return field("critical_dropped") == 1U;}));
    EXPECT_TRUE(wait([this]() {return has_incident();}));
    EXPECT_TRUE(
      wait([this]() {return status().find("\"state\":\"NORMAL\"") != std::string::npos;}));
  }

  // Stops at the next tier 0 loss, before a trigger tick can report it.
  void publish_until_critical_loss(std::size_t bytes)
  {
    const uint64_t before = field("critical_dropped");
    EXPECT_TRUE(
      wait(
        [this, bytes, before]() {
          if (field("critical_dropped") > before) {
            return true;
          }
          publish(bytes);
          return false;
        }));
  }

  void stop(std::chrono::milliseconds drain)
  {
    executor_.remove_node(recorder_);
    (void)recorder_->drain_and_stop(drain);
  }

  uint64_t field(const std::string & name) const
  {
    return json_uint(recorder_->status_json(), name);
  }

  std::string status() const {return recorder_->status_json();}

  bool has_incident() const
  {
    for (const auto & entry : std::filesystem::recursive_directory_iterator(directory_.path())) {
      if (entry.path().filename().string().rfind("incident_", 0U) == 0U) {
        return true;
      }
    }
    return false;
  }

  void move_segments_away() const
  {
    for (const auto & entry : std::filesystem::directory_iterator(directory_.path())) {
      if (std::filesystem::is_directory(entry.path() / "segments")) {
        std::filesystem::rename(entry.path() / "segments", entry.path() / "moved");
      }
    }
  }

  std::vector<std::string> manifests() const
  {
    std::vector<std::filesystem::path> paths;
    for (const auto & entry : std::filesystem::recursive_directory_iterator(directory_.path())) {
      if (entry.path().filename() == "capture.json") {
        paths.push_back(entry.path());
      }
    }
    std::sort(paths.begin(), paths.end());
    std::vector<std::string> result;
    for (const auto & path : paths) {
      std::ifstream stream(path);
      result.emplace_back(
        (std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    }
    return result;
  }

private:
  TestDirectory directory_;
  std::shared_ptr<rclcpp::Node> publisher_node_;
  rclcpp::Publisher<std_msgs::msg::String>::SharedPtr publisher_;
  std::shared_ptr<RecorderNode> recorder_;
  rclcpp::executors::SingleThreadedExecutor executor_;
};

// An incident with a 4 s window is open and ten messages follow it. The backlog
// needs more than 8 s, so the writer is still inside it when the window ends.
// The second alert becomes a trigger at stop, after the window. Returns the
// events on disk before the backlog.
uint64_t fill_open_incident_past_its_window(CutoffRig & rig)
{
  rig.open_incident_by_oversized_message();
  const auto window_end = std::chrono::steady_clock::now() + 4100ms;
  const uint64_t before = rig.field("committed");
  for (int index = 0; index < 10; ++index) {
    rig.publish(200U);
  }
  EXPECT_TRUE(rig.wait([&]() {return rig.field("committed") >= before + 10U;}));
  const uint64_t on_disk = rig.field("committed");
  rig.publish_until_critical_loss(1048576U);
  std::this_thread::sleep_until(window_end);
  EXPECT_GT(rig.field("queue_depth"), 0U);
  return on_disk;
}

const std::vector<rclcpp::Parameter> kOpenIncident{
  {"buffer.post_trigger_seconds", 4.0}, {"storage.failure_injection_delay_ms", 100}};

TEST_F(RecorderNodeTest, LaterTriggerAtCutoffDoesNotCutTheOpenIncidentShort)
{
  CutoffRig rig(kOpenIncident);
  const uint64_t on_disk = fill_open_incident_past_its_window(rig);
  rig.stop(0ms);

  const std::vector<std::string> manifests = rig.manifests();
  ASSERT_EQ(manifests.size(), 2U) << rig.status();
  EXPECT_GE(json_uint(manifests[0], "window_event_count"), on_disk) << manifests[0];
  EXPECT_NE(manifests[0].find("\"links_complete\":true"), std::string::npos) << manifests[0];
  EXPECT_EQ(rig.field("trigger_intent_lost"), 0U);
}

TEST_F(RecorderNodeTest, IncidentWithoutItsTailIsNotCalledComplete)
{
  CutoffRig rig(kOpenIncident);
  (void)fill_open_incident_past_its_window(rig);
  // Closing the segment renames it; without its directory that fails. Moving the
  // directory works for root too, unlike a read-only mode.
  rig.move_segments_away();
  rig.stop(0ms);

  EXPECT_NE(rig.status().find("\"writer_faulted\":true"), std::string::npos) << rig.status();
  const std::vector<std::string> manifests = rig.manifests();
  ASSERT_EQ(manifests.size(), 1U) << rig.status();
  EXPECT_NE(manifests[0].find("\"links_complete\":false"), std::string::npos) << manifests[0];
}

TEST_F(RecorderNodeTest, TriggerJoiningAnIncidentAtCutoffIsNamedInItsManifest)
{
  CutoffRig rig({{"buffer.post_trigger_seconds", 600.0},
      {"storage.failure_injection_delay_ms", 100}});
  rig.open_incident_by_oversized_message();
  rig.publish_until_critical_loss(1048576U);
  rig.stop(0ms);

  const std::vector<std::string> manifests = rig.manifests();
  ASSERT_EQ(manifests.size(), 1U) << rig.status();
  // Exactly the second alert: code 6, payload exhausted, with its topic.
  EXPECT_NE(
    manifests[0].find("\"cutoff_triggers\":[{\"sequence\":"), std::string::npos) << manifests[0];
  EXPECT_NE(manifests[0].find("\"record\":{\"code\":6,"), std::string::npos) << manifests[0];
  EXPECT_NE(manifests[0].find("\"topic\":\"/cutoff\"}}],"), std::string::npos) << manifests[0];
  EXPECT_EQ(rig.field("trigger_intent_lost"), 0U);
}

TEST_F(RecorderNodeTest, TriggersBeyondTheCutoffBudgetAreCounted)
{
  // No budget at all: nothing may be opened, and the trigger must be counted.
  CutoffRig none({{"shutdown.incident_budget_ms", 0},
      {"storage.failure_injection_delay_ms", 100}});
  none.publish_until_critical_loss(1048576U);
  none.stop(0ms);
  EXPECT_TRUE(none.manifests().empty());
  EXPECT_EQ(none.field("trigger_intent_lost"), 1U) << none.status();

  // Two triggers wait: the loss, then the silence of the topic after it, 3 s
  // later and outside the 1 ms window. Opening the first incident takes at least
  // three writes of 100 ms and uses up the 200 ms budget.
  CutoffRig some({{"trigger.dead_topic_timeout_sec", 3.0},
      {"buffer.post_trigger_seconds", 0.001}, {"shutdown.incident_budget_ms", 200},
      {"storage.failure_injection_delay_ms", 100}});
  some.publish_until_critical_loss(1048576U);
  // Trigger ticks are due every 100 ms and run in these spins.
  const auto silent = std::chrono::steady_clock::now() + 3200ms;
  ASSERT_TRUE(some.wait([&]() {return std::chrono::steady_clock::now() > silent;}));
  some.stop(0ms);
  EXPECT_EQ(some.manifests().size(), 1U) << some.status();
  EXPECT_EQ(some.field("trigger_intent_lost"), 1U) << some.status();
}

TEST_F(RecorderNodeTest, AlertAfterAWriterCrashIsCountedAsLost)
{
  // The writer dies on its 8th message, with 16 MB of messages queued behind.
  // Fifteen messages fill 94 % of the buffer and the next one is lost, below the
  // warning at 99.9 %, so the loss alert is the only trigger.
  CutoffRig rig({{"storage.failure_injection_delay_ms", 100},
      {"storage.failure_injection_crash_after_messages", 8}});
  rig.publish_until_critical_loss(1048576U);
  // No spinning: no trigger tick runs, so the alert is still pending at stop.
  ASSERT_TRUE(
    rig.wait(
      [&rig]() {return rig.status().find("\"writer_alive\":false") != std::string::npos;}, false));
  rig.stop(3s);
  EXPECT_EQ(rig.field("trigger_intent_lost"), 1U) << rig.status();
  EXPECT_EQ(rig.field("queue_depth"), 0U);
  EXPECT_NE(rig.status().find("STOPPED_INCOMPLETE"), std::string::npos);
}

TEST_F(RecorderNodeTest, CrashWhileOpeningAnIncidentCountsItsTrigger)
{
  // One topic that never appears raises exactly one trigger.
  CutoffRig rig({{"capture.topics", std::vector<std::string>{"/never_published"}},
      {"trigger.dead_topic_timeout_sec", 0.3},
      {"storage.failure_injection_crash_on_trigger", true}}, false);
  ASSERT_TRUE(
    rig.wait([&rig]() {return rig.status().find("\"writer_alive\":false") != std::string::npos;}));
  EXPECT_EQ(rig.field("trigger_intent_lost"), 1U) << rig.status();
  rig.stop(3s);
  EXPECT_EQ(rig.field("trigger_intent_lost"), 1U) << rig.status();
}

TEST_F(RecorderNodeTest, CrashWithAnOpenIncidentCountsTheMissingManifest)
{
  CutoffRig rig({{"buffer.post_trigger_seconds", 600.0},
      {"storage.failure_injection_crash_after_messages", 1}});
  rig.open_incident_by_oversized_message();
  rig.publish(200U);
  ASSERT_TRUE(
    rig.wait([&rig]() {return rig.status().find("\"writer_alive\":false") != std::string::npos;}));
  rig.stop(3s);
  EXPECT_TRUE(rig.manifests().empty());
  EXPECT_EQ(rig.field("incident_manifest_errors"), 1U) << rig.status();
}

TEST_F(RecorderNodeTest, PublisherTypeChangeGetsANewDurableTopicDefinition)
{
  TestDirectory directory;
  auto parameters = minimal_parameters(directory.path());
  parameters.emplace_back("capture.topics", std::vector<std::string>{"/type_flip"});
  parameters.emplace_back("capture.discovery_period_ms", 10);
  parameters.emplace_back("storage.segment_max_duration_sec", 10.0);
  rclcpp::NodeOptions options;
  options.parameter_overrides(parameters);
  auto recorder = std::make_shared<RecorderNode>(options);
  rclcpp::executors::SingleThreadedExecutor executor;
  executor.add_node(recorder);
  const ChildProcessResult string_result = run_type_churn_publisher("string", executor);
  ASSERT_TRUE(string_result.succeeded())
    << "string publisher process failed: spawn_error=" << string_result.spawn_error
    << " wait_error=" << string_result.wait_error
    << " wait_status=" << string_result.wait_status
    << " timed_out=" << string_result.timed_out;
  ASSERT_TRUE(wait_for_no_publishers(recorder, executor, kPatience));

  const auto graph_settle_deadline = std::chrono::steady_clock::now() + 100ms;
  while (std::chrono::steady_clock::now() < graph_settle_deadline) {
    executor.spin_some();
    std::this_thread::sleep_for(5ms);
  }

  const ChildProcessResult integer_result = run_type_churn_publisher("int32", executor);
  ASSERT_TRUE(integer_result.succeeded())
    << "integer publisher process failed: spawn_error=" << integer_result.spawn_error
    << " wait_error=" << integer_result.wait_error
    << " wait_status=" << integer_result.wait_status
    << " timed_out=" << integer_result.timed_out;
  const std::string status = recorder->status_json();
  EXPECT_EQ(json_uint(status, "graph_coverage_faults"), 0U);
  EXPECT_EQ(json_uint(status, "subscription_failures"), 0U);

  executor.remove_node(recorder);
  EXPECT_TRUE(recorder->drain_and_stop(kPatience));
  const std::set<std::string> schemas = schema_names_for_topic(directory.path(), "/type_flip");
  EXPECT_NE(schemas.find("std_msgs/msg/String"), schemas.end());
  EXPECT_NE(schemas.find("std_msgs/msg/Int32"), schemas.end());
}

TEST_F(RecorderNodeTest, PublisherFanoutCannotOverflowBoundedQosMetadata)
{
  TestDirectory directory;
  auto parameters = minimal_parameters(directory.path());
  parameters.emplace_back("capture.topics", std::vector<std::string>{"/publisher_fanout"});
  parameters.emplace_back("capture.discovery_period_ms", 10);
  rclcpp::NodeOptions options;
  options.parameter_overrides(parameters);
  auto recorder = std::make_shared<RecorderNode>(options);
  auto publisher_node = std::make_shared<rclcpp::Node>("fanout_publishers");
  std::vector<rclcpp::Publisher<std_msgs::msg::String>::SharedPtr> publishers;
  for (std::size_t index = 0U; index < 20U; ++index) {
    publishers.push_back(
      publisher_node->create_publisher<std_msgs::msg::String>("/publisher_fanout", 10));
  }

  rclcpp::executors::SingleThreadedExecutor executor;
  executor.add_node(recorder);
  executor.add_node(publisher_node);
  const auto discovery_deadline = std::chrono::steady_clock::now() + kPatience;
  while (publishers.front()->get_subscription_count() == 0U &&
    std::chrono::steady_clock::now() < discovery_deadline)
  {
    executor.spin_some();
    std::this_thread::sleep_for(10ms);
  }
  ASSERT_GT(publishers.front()->get_subscription_count(), 0U);
  EXPECT_EQ(json_uint(recorder->status_json(), "graph_coverage_faults"), 0U);

  std_msgs::msg::String message;
  message.data = "fanout";
  publishers.front()->publish(message);
  executor.spin_some();
  executor.remove_node(publisher_node);
  executor.remove_node(recorder);
  EXPECT_TRUE(recorder->drain_and_stop(kPatience));
}

TEST_F(RecorderNodeTest, RejectsNegativeDurationBeforeStartingThreads)
{
  TestDirectory directory;
  auto parameters = minimal_parameters(directory.path());
  parameters.emplace_back("storage.segment_max_duration_sec", -1.0);
  rclcpp::NodeOptions options;
  options.parameter_overrides(parameters);
  EXPECT_THROW((void)std::make_shared<RecorderNode>(options), std::invalid_argument);
}

TEST_F(RecorderNodeTest, RejectsNegativeRateSummaryPeriodBeforeStartingThreads)
{
  TestDirectory directory;
  auto parameters = minimal_parameters(directory.path());
  parameters.emplace_back("status.rate_summary_period_ms", -1);
  rclcpp::NodeOptions options;
  options.parameter_overrides(parameters);
  EXPECT_THROW((void)std::make_shared<RecorderNode>(options), std::invalid_argument);
}

TEST_F(RecorderNodeTest, RejectsAnIncidentBudgetOutsideItsRange)
{
  for (const int64_t budget : {int64_t{-1}, int64_t{60001}, INT64_MAX}) {
    TestDirectory directory;
    auto parameters = minimal_parameters(directory.path());
    parameters.emplace_back("shutdown.incident_budget_ms", budget);
    rclcpp::NodeOptions options;
    options.parameter_overrides(parameters);
    EXPECT_THROW((void)std::make_shared<RecorderNode>(options), std::invalid_argument) << budget;
  }
}

TEST_F(RecorderNodeTest, RejectsCaptureOwnedMemoryAboveConfiguredBudget)
{
  TestDirectory directory;
  auto parameters = minimal_parameters(directory.path());
  parameters.emplace_back("buffer.memory_budget_bytes", 1);
  rclcpp::NodeOptions options;
  options.parameter_overrides(parameters);
  EXPECT_THROW((void)std::make_shared<RecorderNode>(options), std::invalid_argument);
}

TEST_F(RecorderNodeTest, RejectsConfiguredTopicsAboveRegistryCapacity)
{
  TestDirectory directory;
  auto parameters = minimal_parameters(directory.path());
  parameters.emplace_back(
    "capture.topics",
    std::vector<std::string>{
        "/topic_1", "/topic_2", "/topic_3", "/topic_4", "/topic_5",
        "/topic_6", "/topic_7", "/topic_8", "/topic_9"});
  rclcpp::NodeOptions options;
  options.parameter_overrides(parameters);
  EXPECT_THROW((void)std::make_shared<RecorderNode>(options), std::invalid_argument);
}

TEST_F(RecorderNodeTest, PrunesOldSessionsBeforePublishingTheCurrentSession)
{
  TestDirectory directory;
  const auto old_session = directory.path() / "capture_legacy";
  std::filesystem::create_directories(old_session);
  std::ofstream(old_session / "evidence.bin", std::ios::binary) << "old evidence";

  auto parameters = minimal_parameters(directory.path());
  parameters.emplace_back("storage.max_sessions", 1);
  rclcpp::NodeOptions options;
  options.parameter_overrides(parameters);
  auto node = std::make_shared<RecorderNode>(options);

  EXPECT_FALSE(std::filesystem::exists(old_session));
  EXPECT_TRUE(std::filesystem::exists(directory.path() / "current_session.json"));
  EXPECT_TRUE(node->drain_and_stop(kPatience));
}

TEST_F(RecorderNodeTest, AcceptsGraduatedPriorityTiersAndTheLegacyAlias)
{
  TestDirectory directory;
  auto parameters = minimal_parameters(directory.path());
  parameters.emplace_back(
    "capture.priority_tier_0", std::vector<std::string>{"/cmd_vel", "/joint_states", "/imu/data"});
  parameters.emplace_back("capture.priority_tier_1", std::vector<std::string>{"/tf"});
  parameters.emplace_back("capture.priority_tier_2", std::vector<std::string>{"/tf_static"});
  parameters.emplace_back("capture.high_priority_topics", std::vector<std::string>{"/diagnostics"});
  rclcpp::NodeOptions options;
  options.parameter_overrides(parameters);
  auto node = std::make_shared<RecorderNode>(options);

  EXPECT_EQ(
    node->get_parameter("capture.priority_tier_0").as_string_array().size(), 3U);
  EXPECT_EQ(node->get_parameter("capture.priority_tier_1").as_string_array().front(), "/tf");
  EXPECT_TRUE(node->drain_and_stop(kPatience));
}

TEST_F(RecorderNodeTest, ConcurrentStopCallersObserveTheSameFinalResult)
{
  TestDirectory directory;
  rclcpp::NodeOptions options;
  options.parameter_overrides(minimal_parameters(directory.path()));
  auto node = std::make_shared<RecorderNode>(options);

  std::atomic<bool> start{false};
  bool first_result = false;
  bool second_result = false;
  std::thread first([&]() {
      while (!start.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      first_result = node->drain_and_stop(kPatience);
    });
  std::thread second([&]() {
      while (!start.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      second_result = node->drain_and_stop(kPatience);
    });
  start.store(true, std::memory_order_release);
  first.join();
  second.join();

  EXPECT_TRUE(first_result);
  EXPECT_TRUE(second_result);
  EXPECT_NE(node->status_json().find("\"state\":\"STOPPED_CLEAN\""), std::string::npos);
}

}  // namespace
}  // namespace blackbox_capture
