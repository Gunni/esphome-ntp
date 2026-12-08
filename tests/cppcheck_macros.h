// For tests/complexity.py's cppcheck run only, which does not see ESPHome's headers: the entity macros the
// components use, so cppcheck reads the classes that use them. Each declares what ESPHome's does: the
// `<name>_<type>_` member and its `set_<name>_<type>()` setter (SUB_*), or a publish when the entity is set.
#pragma once

#define SUB_SENSOR(name) \
 protected: \
  sensor::Sensor *name##_sensor_{nullptr}; \
\
 public: \
  void set_##name##_sensor(sensor::Sensor *s) { this->name##_sensor_ = s; }
#define SUB_TEXT_SENSOR(name) \
 protected: \
  text_sensor::TextSensor *name##_text_sensor_{nullptr}; \
\
 public: \
  void set_##name##_text_sensor(text_sensor::TextSensor *s) { this->name##_text_sensor_ = s; }
#define SUB_BINARY_SENSOR(name) \
 protected: \
  binary_sensor::BinarySensor *name##_binary_sensor_{nullptr}; \
\
 public: \
  void set_##name##_binary_sensor(binary_sensor::BinarySensor *s) { this->name##_binary_sensor_ = s; }
#define PUBLISH_STATE(entity, ...) \
  do { \
    if ((entity) != nullptr) \
      (entity)->publish_state(__VA_ARGS__); \
  } while (0)
