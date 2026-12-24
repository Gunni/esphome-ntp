// The few logging names transport_bsd.cpp uses, as no-ops: the host test builds it without ESPHome.
#pragma once

#define ESPHOME_LOG_TAG(name, text) [[maybe_unused]] static constexpr const char *name = text
#define LOG_STR_LITERAL(s) s
#define YESNO(b) ((b) ? "YES" : "NO")
#define ESP_LOGD(tag, ...) ((void) (tag))
