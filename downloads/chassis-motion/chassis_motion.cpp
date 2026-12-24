// 默认只读。--check 只发零速，--move 会让底盘前进。
#include <chrono>
#include <cstdint>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <geometry_msgs/msg/twist.hpp>
#include <rcl_interfaces/srv/get_parameters.hpp>
#include <rcl_interfaces/srv/set_parameters_atomically.hpp>
#include <rclcpp/rclcpp.hpp>
#include <std_srvs/srv/trigger.hpp>

using namespace std::chrono_literals;
using std::this_thread::sleep_for;
using Clock = std::chrono::steady_clock;
using Get = rcl_interfaces::srv::GetParameters;
using Set = rcl_interfaces::srv::SetParametersAtomically;
using Stop = std_srvs::srv::Trigger;
using Twist = geometry_msgs::msg::Twist;
using State = std::map<std::string, rclcpp::ParameterValue>;

const std::map<std::string, double> limits{
    {"max_linear_velocity", 0.20}, {"max_angular_velocity", 0.50},
    {"linear_acceleration", 0.20}, {"linear_deceleration", 0.40},
    {"angular_acceleration", 0.50}, {"angular_deceleration", 0.50}};

template <typename S>
auto call(const rclcpp::Node::SharedPtr &node, const std::shared_ptr<rclcpp::Client<S>> &client,
          const std::shared_ptr<typename S::Request> &request) {
  auto future = client->async_send_request(request);
  if (rclcpp::spin_until_future_complete(node, future, 150ms) != rclcpp::FutureReturnCode::SUCCESS) {
    client->remove_pending_request(future);
    throw std::runtime_error(std::string(client->get_service_name()) + " 调用超时或中断");
  }
  return future.get();
}

void run(const std::string &mode) {
  auto node = rclcpp::Node::make_shared("h1_motion_example");
  auto get = node->create_client<Get>("/chassis/get_motion_limits");
  auto set = node->create_client<Set>("/chassis/set_motion_limits");
  auto stop = node->create_client<Stop>("/chassis/stop_motion");
  if (!get->wait_for_service(3s) ||
      (!mode.empty() && (!set->wait_for_service(3s) || !stop->wait_for_service(3s)))) {
    throw std::runtime_error("未发现所需服务，请检查固件和通信");
  }
  auto query = std::make_shared<Get::Request>();
  query->names = {"phase", "revision", "publisher_node", "ready", "reason", "stopped",
                  "feedback_valid", "target_linear", "target_angular", "at_target"};
  for (const auto &item : limits) query->names.push_back(item.first);
  auto read = [&]() {
    const auto response = call(node, get, query);
    State s;
    for (size_t i = 0; i < query->names.size(); ++i)
      s.emplace(query->names[i], rclcpp::ParameterValue(response->values.at(i)));
    return s;
  };
  const auto state = read();
  for (const auto &[name, value] : state)
    std::cout << name << " = " << rclcpp::Parameter(name, value).value_to_string() << '\n';
  if (mode.empty()) return;
  if (state.at("phase").get<std::string>() != "idle" || !state.at("ready").get<bool>())
    throw std::runtime_error("底盘未就绪，请检查 phase 和 reason");
  const auto rev = state.at("revision").get<int64_t>();
  const auto full = state.at("publisher_node").get<std::string>();
  if (full != "/chassis_sdk/drive_" + std::to_string(rev))
    throw std::runtime_error("发布者名称与本次配置不匹配");

  // region configure
  auto request = std::make_shared<Set::Request>();
  request->parameters.push_back(rclcpp::Parameter("revision", rev).to_parameter_msg());
  for (const auto &[key, value] : limits)
    request->parameters.push_back(rclcpp::Parameter(key, value).to_parameter_msg());
  const auto result = call(node, set, request)->result;
  if (!result.successful) throw std::runtime_error(result.reason);
  // endregion configure

  auto verify = [&](bool allow_configured = false) {
    auto s = read();
    const auto phase = s.at("phase").get<std::string>();
    if (s.at("revision").get<int64_t>() != rev || !s.at("feedback_valid").get<bool>() ||
        !(phase == "active" || (allow_configured && phase == "configured")))
      throw std::runtime_error("会话失效或反馈无效 " + s.at("reason").get<std::string>());
    return s;
  };
  auto release = [&]() {
    // Trigger 不带版本号，仅在本次会话仍有效时请求停止。
    const auto s = read();
    const auto phase = s.at("phase").get<std::string>();
    if (s.at("revision").get<int64_t>() == rev && (phase == "configured" || phase == "active")) {
      auto out = call(node, stop, std::make_shared<Stop::Request>());
      if (!out->success) throw std::runtime_error(out->message);
    }
  };

  try {
    const auto configured = verify(true);
    if (configured.at("phase").get<std::string>() != "configured")
      throw std::runtime_error("配置未确认");
    for (const auto &[key, value] : limits)
      if (configured.at(key).get<double>() != value) throw std::runtime_error("参数读回不一致");

    // region handshake
    const auto split = full.rfind('/');
    auto driver = rclcpp::Node::make_shared(
        full.substr(split + 1), full.substr(0, split),
        rclcpp::NodeOptions().use_global_arguments(false).start_parameter_services(false));
    auto pub = driver->create_publisher<Twist>("/cmd_vel", 1);
    auto deadline = Clock::now() + 2s;
    while (true) {
      if (Clock::now() >= deadline) throw std::runtime_error("未获得底盘控制权");
      if (pub->get_subscription_count() > 0) {
        pub->publish(Twist{});  // 首条必须是零速
        sleep_for(50ms);
        if (verify(true).at("phase").get<std::string>() == "active") break;
      } else {
        sleep_for(50ms);
      }
    }
    // endregion handshake

    // region drive
    if (mode == "--move") {
      Twist target;
      target.linear.x = 0.10;  // m/s
      const auto until = Clock::now() + 1s;
      while (Clock::now() < until) {
        verify();
        if (Clock::now() >= until) break;
        pub->publish(target);
        sleep_for(50ms);
      }
    }
    deadline = Clock::now() + 3s;
    while (true) {
      if (Clock::now() >= deadline) throw std::runtime_error("未确认双轮停稳");
      pub->publish(Twist{});
      sleep_for(50ms);
      const auto s = verify();
      if (s.at("target_linear").get<double>() == 0.0 && s.at("target_angular").get<double>() == 0.0 &&
          s.at("at_target").get<bool>() && s.at("stopped").get<bool>()) break;
    }
    // endregion drive
  } catch (...) {
    if (rclcpp::ok()) release();
    throw;
  }
  release();
  const auto until = Clock::now() + 2s;
  while (Clock::now() < until) {
    const auto s = read();
    const auto phase = s.at("phase").get<std::string>();
    if (phase == "idle" && s.at("revision").get<int64_t>() != rev && s.at("stopped").get<bool>()) {
      std::cout << "双轮已停稳，本次配置已释放\n";
      return;
    }
    if (phase == "fault" || s.at("revision").get<int64_t>() != rev) break;
    sleep_for(50ms);
  }
  throw std::runtime_error("释放状态未确认，请检查底盘");
}

int main(int argc, char **argv) {
  const std::string mode = argc == 2 ? argv[1] : "";
  if (argc != 1 && (argc != 2 || (mode != "--check" && mode != "--move"))) {
    std::cerr << "用法 h1_chassis [--check | --move]\n";
    return 2;
  }
  rclcpp::init(0, nullptr);
  int code = 0;
  try {
    run(mode);
  } catch (const std::exception &e) {
    std::cerr << "示例已中断，请确认停稳。" << e.what() << '\n';
    code = 1;
  }
  if (rclcpp::ok()) rclcpp::shutdown();
  return code;
}
