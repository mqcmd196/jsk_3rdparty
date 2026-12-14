#pragma once

#include <ArduinoJson.h>
#include <micro_ros_platformio.h>
#include <rcl/rcl.h>
#include <rclc/rclc.h>
#include <rclc/executor.h>
#include <rmw_microros/rmw_microros.h>
#include <geometry_msgs/msg/point.h>
#include <rcl_interfaces/msg/log.h>
#include <std_msgs/msg/string.h>
#include <std_msgs/msg/u_int32.h>

#ifndef EYE_ROS_NAMESPACE
#define EYE_ROS_NAMESPACE ""
#endif
#ifndef EYE_ROS_DOMAIN_ID
#define EYE_ROS_DOMAIN_ID 0
#endif

namespace eye_ros {
// rclc retains this allocator through executor and support finalization.
rcl_allocator_t allocator;
rclc_support_t support = {};
rcl_node_t node;
rclc_executor_t executor;
rcl_publisher_t log_publisher, hash_publisher;
rcl_subscription_t gaze_subscription, emotion_subscription, config_subscription;
unsigned int initialized = 0;
bool connected = false;
bool configured = false;
uint32_t config_hash = 0;
geometry_msgs__msg__Point gaze_message;
std_msgs__msg__String emotion_message, config_message;
char emotion_buffer[128];
char config_buffer[6144];

void log(uint8_t level, const char *format, va_list args)
{
  if (!connected) return;
  char buffer[256];
  vsnprintf(buffer, sizeof(buffer), format, args);
  rcl_interfaces__msg__Log message = {};
  message.level = level;
  const char *name = EYE_ROS_NAMESPACE "/eye_display";
  message.name.data = const_cast<char *>(name);
  message.name.size = strlen(name);
  message.name.capacity = message.name.size + 1;
  message.msg.data = buffer;
  message.msg.size = strlen(buffer);
  message.msg.capacity = sizeof(buffer);
  message.file.data = message.function.data = const_cast<char *>("");
  message.file.capacity = message.function.capacity = 1;
  (void)rcl_publish(&log_publisher, &message, nullptr);
}
}

class EyeManagerIO : public EyeManager {
public:
#define EYE_ROS_LOG(method, level) \
  void method(const char *format, ...) override { \
    va_list args; \
    va_start(args, format); \
    eye_ros::log(level, format, args); \
    va_end(args); \
  }
  // Keep the serial transport free of console output.
  void logdebug(const char *, ...) override {}
  EYE_ROS_LOG(loginfo, rcl_interfaces__msg__Log__INFO)
  EYE_ROS_LOG(logwarn, rcl_interfaces__msg__Log__WARN)
  EYE_ROS_LOG(logerror, rcl_interfaces__msg__Log__ERROR)
  EYE_ROS_LOG(logfatal, rcl_interfaces__msg__Log__FATAL)
#undef EYE_ROS_LOG
};

extern EyeManagerIO eye;

namespace eye_ros {
void receive_gaze(const void *data)
{
  const auto &message = *static_cast<const geometry_msgs__msg__Point *>(data);
  if (isfinite(message.x) && isfinite(message.y)) {
    eye.set_gaze_direction(message.x, message.y);
  }
}

void receive_emotion(const void *data)
{
  if (configured) {
    eye.set_emotion(static_cast<const std_msgs__msg__String *>(data)->data.data);
  }
}

void receive_configuration(const void *data)
{
  const auto &message = *static_cast<const std_msgs__msg__String *>(data);
  uint32_t hash = 2166136261u;
  for (size_t i = 0; i < message.data.size; ++i) {
    hash = (hash ^ static_cast<uint8_t>(message.data.data[i])) * 16777619u;
  }
  if (configured && hash == config_hash) return;

  std::map<std::string, EyeAsset> assets;
  std::string initial_emotion;
  {
    // LovyanGFX caches the PNG decoder across frames. Reclaim its buffer
    // before allocating the JSON document for a new configuration.
    eye.release_png_memory();
    DynamicJsonDocument document(12288);
    auto error = deserializeJson(document, message.data.data, message.data.size);
    if (error) {
      eye.logerror("Invalid eye configuration JSON: %s", error.c_str());
      return;
    }
    JsonObject settings = document["eye_asset"];
    JsonArray names = settings["names"];
    if (names.isNull() || names.size() == 0 ||
        !document["mode_right"].is<bool>() || !document["direction"].is<int>()) {
      eye.logerror("Missing eye configuration fields");
      return;
    }
    for (JsonVariant name_value : names) {
      const char *name = name_value.as<const char *>();
      if (!name || !name[0] || strlen(name) >= sizeof(emotion_buffer) ||
          !settings[name].is<JsonObject>() || assets.count(name)) {
        eye.logerror("Invalid eye asset name");
        return;
      }
      if (initial_emotion.empty()) initial_emotion = name;
      EyeAsset asset;
      asset.name = name;
      asset.direction = document["direction"].as<int>();
      asset.invert_rl = !document["mode_right"].as<bool>();
      JsonObject source = settings[name];
      asset.path_outline = source["path_outline"] | asset.path_outline.c_str();
      asset.path_iris = source["path_iris"] | asset.path_iris.c_str();
      asset.path_pupil = source["path_pupil"] | asset.path_pupil.c_str();
      asset.path_reflex = source["path_reflex"] | asset.path_reflex.c_str();
      asset.path_upperlid = source["path_upperlid"] | asset.path_upperlid.c_str();
      asset.upperlid_default_pos_x = source["upperlid_default_pos_x"] | asset.upperlid_default_pos_x;
      asset.upperlid_default_pos_y = source["upperlid_default_pos_y"] | asset.upperlid_default_pos_y;
      asset.upperlid_default_theta = source["upperlid_default_theta"] | asset.upperlid_default_theta;
      if (source.containsKey("upperlid_position")) {
        if (!source["upperlid_position"].is<JsonArray>()) return;
        asset.upperlid_position.clear();
        for (JsonVariant position : source["upperlid_position"].as<JsonArray>()) {
          if (!position.is<int>()) return;
          asset.upperlid_position.push_back(position.as<int>());
        }
      }
      assets.emplace(name, std::move(asset));
    }
  }
  eye.eye_asset_map.swap(assets);
  eye.set_emotion(initial_emotion);
  eye.init();
  eye.update_look();
  config_hash = hash;
  configured = true;
  eye.loginfo("Eye configuration applied");
}

void destroy_entities()
{
  connected = false;
  if (initialized >= 1) {
    rmw_uros_set_context_entity_destroy_session_timeout(
        rcl_context_get_rmw_context(&support.context), 0);
  }
  if (initialized >= 8) (void)rclc_executor_fini(&executor);
  if (initialized >= 7) (void)rcl_subscription_fini(&config_subscription, &node);
  if (initialized >= 6) (void)rcl_subscription_fini(&emotion_subscription, &node);
  if (initialized >= 5) (void)rcl_subscription_fini(&gaze_subscription, &node);
  if (initialized >= 4) (void)rcl_publisher_fini(&hash_publisher, &node);
  if (initialized >= 3) (void)rcl_publisher_fini(&log_publisher, &node);
  if (initialized >= 2) (void)rcl_node_fini(&node);
  if (initialized >= 1) (void)rclc_support_fini(&support);
  initialized = 0;
  rcl_reset_error();
}

bool create_entities()
{
  support = {};
  node = rcl_get_zero_initialized_node();
  executor = rclc_executor_get_zero_initialized_executor();
  log_publisher = rcl_get_zero_initialized_publisher();
  hash_publisher = rcl_get_zero_initialized_publisher();
  gaze_subscription = rcl_get_zero_initialized_subscription();
  emotion_subscription = rcl_get_zero_initialized_subscription();
  config_subscription = rcl_get_zero_initialized_subscription();
  allocator = rcl_get_default_allocator();
  auto options = rcl_get_zero_initialized_init_options();
  if (rcl_init_options_init(&options, allocator) != RCL_RET_OK) return false;
  rcl_ret_t result = rcl_init_options_set_domain_id(&options, EYE_ROS_DOMAIN_ID);
  if (result == RCL_RET_OK) {
    result = rclc_support_init_with_options(&support, 0, nullptr, &options, &allocator);
  }
  (void)rcl_init_options_fini(&options);
  if (result != RCL_RET_OK) return false;
  initialized = 1;

#define EYE_ROS_INIT(expression) \
  if ((expression) != RCL_RET_OK) { destroy_entities(); return false; } \
  ++initialized;
  auto node_options = rcl_node_get_default_options();
  node_options.enable_rosout = false;
  EYE_ROS_INIT(rclc_node_init_with_options(&node, "eye_display", EYE_ROS_NAMESPACE,
                                         &support, &node_options))
  EYE_ROS_INIT(rclc_publisher_init_default(&log_publisher, &node,
      ROSIDL_GET_MSG_TYPE_SUPPORT(rcl_interfaces, msg, Log), "/rosout"))
  EYE_ROS_INIT(rclc_publisher_init_best_effort(&hash_publisher, &node,
      ROSIDL_GET_MSG_TYPE_SUPPORT(std_msgs, msg, UInt32), "~/configuration_hash"))
  // Reserve one history slot per subscription in micro_ros.meta.
  auto qos = rmw_qos_profile_default;
  qos.depth = 1;
  EYE_ROS_INIT(rclc_subscription_init(&gaze_subscription, &node,
      ROSIDL_GET_MSG_TYPE_SUPPORT(geometry_msgs, msg, Point), "~/look_at", &qos))
  EYE_ROS_INIT(rclc_subscription_init(&emotion_subscription, &node,
      ROSIDL_GET_MSG_TYPE_SUPPORT(std_msgs, msg, String), "~/eye_status", &qos))
  EYE_ROS_INIT(rclc_subscription_init(&config_subscription, &node,
      ROSIDL_GET_MSG_TYPE_SUPPORT(std_msgs, msg, String), "~/config", &qos))
  EYE_ROS_INIT(rclc_executor_init(&executor, &support.context, 3, &allocator))
#undef EYE_ROS_INIT
  emotion_message.data = {emotion_buffer, 0, sizeof(emotion_buffer)};
  config_message.data = {config_buffer, 0, sizeof(config_buffer)};
  if (rclc_executor_add_subscription(&executor, &config_subscription, &config_message,
                                    receive_configuration, ON_NEW_DATA) != RCL_RET_OK ||
      rclc_executor_add_subscription(&executor, &gaze_subscription, &gaze_message,
                                    receive_gaze, ON_NEW_DATA) != RCL_RET_OK ||
      rclc_executor_add_subscription(&executor, &emotion_subscription, &emotion_message,
                                    receive_emotion, ON_NEW_DATA) != RCL_RET_OK) {
    destroy_entities();
    return false;
  }
  connected = true;
  return true;
}
}

void setup_micro_ros()
{
  set_microros_serial_transports(Serial);
}

void spin_micro_ros()
{
  static uint32_t last_check = 0;
  const uint32_t now = millis();
  if (now - last_check >= 1000) {
    last_check = now;
    if (rmw_uros_ping_agent(50, 1) != RMW_RET_OK) {
      if (eye_ros::connected) eye_ros::destroy_entities();
    } else if (!eye_ros::connected) {
      eye_ros::create_entities();
    }
    if (eye_ros::connected) {
      std_msgs__msg__UInt32 message = {};
      message.data = eye_ros::configured ? eye_ros::config_hash : 0;
      (void)rcl_publish(&eye_ros::hash_publisher, &message, nullptr);
    }
  }
  if (eye_ros::connected) {
    (void)rclc_executor_spin_some(&eye_ros::executor, RCL_MS_TO_NS(1));
  }
}
