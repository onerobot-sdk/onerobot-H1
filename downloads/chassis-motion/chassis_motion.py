#!/usr/bin/env python3
"""H1 /cmd_vel 示例。默认只读，--check 只发零速，--move 会让底盘前进。"""
import argparse
from time import monotonic, sleep

import rclpy
from geometry_msgs.msg import Twist
from rcl_interfaces.srv import GetParameters, SetParametersAtomically
from rclpy.parameter import Parameter, parameter_value_to_python
from std_srvs.srv import Trigger

LIMITS = {
    "max_linear_velocity": 0.20, "max_angular_velocity": 0.50,
    "linear_acceleration": 0.20, "linear_deceleration": 0.40,
    "angular_acceleration": 0.50, "angular_deceleration": 0.50,
}
KEYS = ["phase", "revision", "publisher_node", "ready", "reason", "stopped",
        "feedback_valid", "target_linear", "target_angular", "at_target", *LIMITS]


def run(node, args):
    get = node.create_client(GetParameters, "/chassis/get_motion_limits")
    set_limits = node.create_client(SetParametersAtomically, "/chassis/set_motion_limits")
    stop = node.create_client(Trigger, "/chassis/stop_motion")

    def call(client, request, timeout=0.15):
        future = client.call_async(request)
        rclpy.spin_until_future_complete(node, future, timeout_sec=timeout)
        if not future.done():
            client.remove_pending_request(future)
            raise RuntimeError(f"{client.srv_name} 超时")
        return future.result()

    def read():
        values = call(get, GetParameters.Request(names=KEYS)).values
        return dict(zip(KEYS, map(parameter_value_to_python, values), strict=True))

    for client in ([get, set_limits, stop] if args.check or args.move else [get]):
        if not client.wait_for_service(timeout_sec=3.0):
            raise RuntimeError(f"未发现 {client.srv_name}，请检查固件和通信")

    state = read()
    print(state)
    if not (args.check or args.move):
        return
    if state["phase"] != "idle" or not state["ready"]:
        raise RuntimeError(state["reason"] or "底盘未就绪")
    rev = state["revision"]
    namespace, name = state["publisher_node"].rsplit("/", 1)
    if namespace != "/chassis_sdk" or name != f"drive_{rev}":
        raise RuntimeError("发布者名称与本次配置不匹配")

    # region configure
    params = [Parameter(key, value=value).to_parameter_msg()
              for key, value in {"revision": rev, **LIMITS}.items()]
    result = call(set_limits, SetParametersAtomically.Request(parameters=params)).result
    if not result.successful:
        raise RuntimeError(result.reason)
    # endregion configure

    driver = None
    try:
        def verify(*phases):
            s = read()
            if s["revision"] != rev or s["phase"] not in phases or not s["feedback_valid"]:
                raise RuntimeError(s["reason"] or "会话已失效或反馈无效")
            return s

        configured = verify("configured")
        if any(configured[k] != v for k, v in LIMITS.items()):
            raise RuntimeError("参数读回不一致")

        # region handshake
        driver = rclpy.create_node(name, namespace=namespace, use_global_arguments=False,
                                   start_parameter_services=False, enable_rosout=False)
        pub = driver.create_publisher(Twist, "/cmd_vel", 1)
        deadline = monotonic() + 2.0
        while monotonic() < deadline:
            if pub.get_subscription_count():
                pub.publish(Twist())  # 首条必须是零速
                sleep(0.05)
                if verify("configured", "active")["phase"] == "active":
                    break
            else:
                sleep(0.05)
        else:
            raise RuntimeError("未获得底盘控制权")
        # endregion handshake

        # region drive
        if args.move:
            target = Twist()
            target.linear.x = 0.10  # m/s，仅 --move 模式执行
            until = monotonic() + 1.0
            while monotonic() < until:
                verify("active")
                if monotonic() >= until:
                    break
                pub.publish(target)
                sleep(0.05)

        # 持续发零速，让底盘按配置减速。停稳后再释放。
        deadline = monotonic() + 3.0
        while monotonic() < deadline:
            pub.publish(Twist())
            sleep(0.05)
            s = verify("active")
            if (s["target_linear"] == s["target_angular"] == 0.0
                    and s["at_target"] and s["stopped"]):
                break
        else:
            raise RuntimeError("未确认双轮停稳")
        # endregion drive
    finally:
        try:
            # Trigger 不带会话标识，勿主动停止其他客户端的会话。
            if rclpy.ok():
                s = read()
                if s["revision"] == rev and s["phase"] in ("configured", "active"):
                    result = call(stop, Trigger.Request())
                    if not result.success:
                        raise RuntimeError(result.message)
        finally:
            if driver is not None:
                driver.destroy_node()

    deadline = monotonic() + 2.0
    while monotonic() < deadline:
        s = read()
        if s["phase"] == "idle" and s["revision"] != rev and s["stopped"]:
            print("双轮已停稳，本次配置已释放")
            return
        if s["phase"] == "fault" or s["revision"] != rev:
            break
        sleep(0.05)
    raise RuntimeError("释放状态未确认，请检查底盘")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--check", action="store_true", help="写入参数并用零速验证")
    modes.add_argument("--move", action="store_true", help="真机会前进，请先清空场地")
    options = parser.parse_args()
    rclpy.init(args=[])
    client_node = rclpy.create_node("h1_motion_example", start_parameter_services=False)
    try:
        run(client_node, options)
    except (Exception, KeyboardInterrupt) as exc:
        raise SystemExit(f"示例已中断，请确认停稳。{exc}") from exc
    finally:
        client_node.destroy_node()
        if rclpy.ok():
            rclpy.shutdown()
