#include "runtime/runtime_config_file.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <yaml.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "runtime/server_history.h"

namespace mocktail {
namespace runtime {
namespace {

constexpr std::size_t kMaximumRuntimeConfigBytes = 1024U * 1024U;

using ValueMap = std::unordered_map<std::string, std::string>;

class LayeredEnvironment final : public Environment {
 public:
  LayeredEnvironment(const Environment& primary, ValueMap fallback)
      : primary_(primary), fallback_(std::move(fallback)) {}

  std::optional<std::string> Get(std::string_view name) const override {
    const std::optional<std::string> primary = primary_.Get(name);
    if (primary.has_value()) {
      return primary;
    }
    const auto found = fallback_.find(std::string(name));
    return found == fallback_.end() ? std::nullopt
                                    : std::optional<std::string>(found->second);
  }

 private:
  const Environment& primary_;
  ValueMap fallback_;
};

std::string Scalar(const yaml_node_t* node) {
  if (node == nullptr || node->type != YAML_SCALAR_NODE) {
    return {};
  }
  return std::string(reinterpret_cast<const char*>(node->data.scalar.value),
                     node->data.scalar.length);
}

bool ReadMapping(yaml_document_t* document, const yaml_node_t* mapping,
                 const std::string& section, ValueMap* values,
                 std::string* error) {
  if (mapping == nullptr || mapping->type != YAML_MAPPING_NODE) {
    *error = section + " must be a mapping";
    return false;
  }
  std::unordered_set<std::string> keys;
  for (yaml_node_pair_t* pair = mapping->data.mapping.pairs.start;
       pair != mapping->data.mapping.pairs.top; ++pair) {
    const yaml_node_t* key_node = yaml_document_get_node(document, pair->key);
    const yaml_node_t* value_node =
        yaml_document_get_node(document, pair->value);
    const std::string key = Scalar(key_node);
    if (key.empty() || value_node == nullptr) {
      *error = section + " contains a non-scalar or empty key";
      return false;
    }
    if (!keys.insert(key).second) {
      *error = section + " contains duplicate key: " + key;
      return false;
    }
    const std::string value = Scalar(value_node);
    if (value_node->type != YAML_SCALAR_NODE) {
      *error = section + "." + key + " must be a scalar";
      return false;
    }
    (*values)[section + "." + key] = value;
  }
  return true;
}

bool ReadNestedMapping(yaml_document_t* document, const yaml_node_t* mapping,
                       const std::string& section, int remaining_depth,
                       ValueMap* values, std::string* error) {
  if (mapping == nullptr || mapping->type != YAML_MAPPING_NODE) {
    *error = section + " must be a mapping";
    return false;
  }
  std::unordered_set<std::string> keys;
  for (yaml_node_pair_t* pair = mapping->data.mapping.pairs.start;
       pair != mapping->data.mapping.pairs.top; ++pair) {
    const yaml_node_t* key_node = yaml_document_get_node(document, pair->key);
    const yaml_node_t* value_node =
        yaml_document_get_node(document, pair->value);
    const std::string key = Scalar(key_node);
    if (key.empty() || value_node == nullptr) {
      *error = section + " contains a non-scalar or empty key";
      return false;
    }
    if (!keys.insert(key).second) {
      *error = section + " contains duplicate key: " + key;
      return false;
    }
    const std::string path = section + "." + key;
    if (value_node->type == YAML_SCALAR_NODE) {
      (*values)[path] = Scalar(value_node);
      continue;
    }
    if (value_node->type != YAML_MAPPING_NODE || remaining_depth <= 0) {
      *error = path + " must be a scalar";
      return false;
    }
    if (!ReadNestedMapping(document, value_node, path, remaining_depth - 1,
                           values, error)) {
      return false;
    }
  }
  return true;
}

bool ParseBoolean(std::string_view value, bool* parsed) {
  if (value == "true") {
    *parsed = true;
    return true;
  }
  if (value == "false") {
    *parsed = false;
    return true;
  }
  return false;
}

bool ParsePositiveInt(std::string_view value, int* parsed) {
  const char* begin = value.data();
  const char* end = begin + value.size();
  const auto result = std::from_chars(begin, end, *parsed);
  return result.ec == std::errc() && result.ptr == end && *parsed > 0;
}

// Most configuration keys are the same shape: look one key up, validate it,
// write it into the environment under a known variable. Those are declared as
// data in the k*Fields tables below and walked by ApplyFields, so a key cannot
// be accepted without being handled, or handled without being accepted.
//
// Keys that do not fit stay as explicit code in ValidateAndMap: the ones that
// validate a value through a parser with its own rules (graphics.backend,
// performance.physics_worker_mode, ...), the ones whose value
// is cross-checked against another key (network.proxy_host with
// network.proxy_port), and the ones that read a nested mapping (device).
enum class FieldKind {
  // Value must be one of `literals`, a space-separated list. Stored verbatim.
  kEnum,
  // Value must parse as an unsigned integer within [minimum, maximum]. Stored
  // verbatim, as the original spelling.
  kBoundedUnsigned,
  // Value must parse as a positive integer. Stored as decimal, which normalises
  // "  7  " and "007" into one spelling.
  kPositiveInt,
  // Strict true/false. Stored as "1"/"0".
  kBooleanDigits,
  // Strict true/false. Stored as "on"/"off".
  kBooleanOnOff,
  // Non-empty, no control bytes, at most `maximum` bytes.
  kBoundedRequiredString,
  // As above, but an empty value is allowed: an empty Discord presence field
  // hides that field rather than failing the load.
  kBoundedOptionalString,
  // A bindable key name from runtime/bindable_keys.h, or "off".
  kOverlayEditKey,
  // No validation at all. Only for values the consumer re-validates itself.
  kPassthrough,
  // Comma-separated setting keys: lower-case letters, digits, '_', '.' and
  // ',', at most 512 bytes. Only the settings window reads the value.
  kSettingKeyList,
  // A non-empty absolute file path.
  kAbsolutePath,
};

// A constructor rather than default member initialisers, so the short rows stay
// short without tripping -Wmissing-field-initializers.
struct Field {
  constexpr Field(std::string_view key, std::string_view variable_name,
                  FieldKind field_kind = FieldKind::kPassthrough,
                  std::uint32_t low = 0, std::uint32_t high = 0,
                  std::string_view allowed = {})
      : yaml(key),
        variable(variable_name),
        kind(field_kind),
        // Low is the lower bound for kBoundedUnsigned, and the byte ceiling for
        // the string kinds.
        minimum(low),
        maximum(high),
        literals(allowed) {}

  std::string_view yaml;
  std::string_view variable;
  FieldKind kind;
  std::uint32_t minimum;
  std::uint32_t maximum;
  std::string_view literals;
};

constexpr std::array<Field, 7> kGraphicsFields{
    Field{"graphics.vsync", "MOCKTAIL_VSYNC", FieldKind::kEnum, 0, 0,
          "auto on off"},
    Field{"graphics.texture_compression", "MOCKTAIL_ETC2_BC_TRANSCODE",
          FieldKind::kBooleanDigits},
    Field{"graphics.smooth_texture_loading", "MOCKTAIL_ETC2_ENCODE_BUDGET",
          FieldKind::kBooleanDigits},
    Field{"assets.overlay", "MOCKTAIL_ASSET_OVERLAY", FieldKind::kBooleanDigits},
    Field{"assets.texture_overrides", "MOCKTAIL_TEXTURE_OVERRIDES",
          FieldKind::kBooleanDigits},
    Field{"graphics.present_mode", "MOCKTAIL_PRESENT_MODE", FieldKind::kEnum, 0,
          0, "auto fifo mailbox immediate"},
    Field{"graphics.pipeline_cache", "MOCKTAIL_PIPELINE_CACHE_MODE",
          FieldKind::kEnum, 0, 0, "on off clear"},
};

constexpr std::array<Field, 4> kPerformanceFields{
    Field{"performance.texture_memory_mb", "MOCKTAIL_TEXTURE_MEMORY_MB",
          FieldKind::kBoundedUnsigned, 0, 65536},
    Field{"audio.buffer_samples", "MOCKTAIL_AUDIO_BUFFER_SAMPLES",
          FieldKind::kBoundedUnsigned, 0, 8192},
    Field{"performance.multithreaded_rendering",
          "MOCKTAIL_MULTITHREADED_RENDERING", FieldKind::kBooleanDigits},
    Field{"performance.mangohud", "MANGOHUD", FieldKind::kBooleanDigits},
};

constexpr std::array<Field, 5> kWindowAndDeviceFields{
    Field{"audio.output_device", "MOCKTAIL_AUDIO_OUTPUT_DEVICE",
          FieldKind::kBoundedRequiredString, 0, 512},
    Field{"audio.input_device", "MOCKTAIL_AUDIO_INPUT_DEVICE",
          FieldKind::kBoundedRequiredString, 0, 512},
    Field{"window.width", "MOCKTAIL_WIN_WIDTH", FieldKind::kPositiveInt},
    Field{"window.height", "MOCKTAIL_WIN_HEIGHT", FieldKind::kPositiveInt},
    Field{"window.exclusive_fullscreen", "MOCKTAIL_WIN_EXCLUSIVE_FULLSCREEN",
          FieldKind::kBooleanDigits},
};

constexpr std::array<Field, 8> kInputFields{
    Field{"window.high_dpi", "MOCKTAIL_WIN_HIGH_DPI",
          FieldKind::kBooleanDigits},
    Field{"window.close_on_leave", "MOCKTAIL_WIN_CLOSE_ON_LEAVE",
          FieldKind::kBooleanDigits},
    Field{"input.touch_enabled", "MOCKTAIL_TOUCH_MODE",
          FieldKind::kBooleanOnOff},
    Field{"input.raw_mouse", "MOCKTAIL_RAW_MOUSE", FieldKind::kBooleanOnOff},
    Field{"input.anti_afk", "NIGHTCAP_ANTI_AFK", FieldKind::kBooleanOnOff},
    Field{"input.controller_deadzone", "MOCKTAIL_CONTROLLER_DEADZONE",
          FieldKind::kBoundedUnsigned, 0, kMaximumControllerDeadzone},
    Field{"input.pump_hz", "MOCKTAIL_INPUT_PUMP_HZ",
          FieldKind::kBoundedUnsigned, 60, 360},
    Field{"compatibility.desktop_playability",
          "MOCKTAIL_DESKTOP_PLAYABILITY", FieldKind::kBooleanDigits},
};

constexpr std::array<Field, 8> kVRFields{
    Field{"vr.play_button", "NIGHTCAP_VR_PLAY_BUTTON",
          FieldKind::kBooleanDigits},
    Field{"vr.anti_aliasing", "MOCKTAIL_VR_ANTI_ALIASING", FieldKind::kEnum, 0,
          0, "fxaa smaa off"},
    Field{"vr.spatial_toolbar", "MOCKTAIL_VR_SPATIAL_TOOLBAR",
          FieldKind::kBooleanOnOff},
    Field{"vr.runtime_manifest", "XR_RUNTIME_JSON", FieldKind::kAbsolutePath},
    Field{"vr.runtime", "MOCKTAIL_VR_RUNTIME", FieldKind::kEnum, 0, 0,
          "auto system wivrn monado steamvr alvr"},
    Field{"vr.desktop_mirror", "MOCKTAIL_VR_DESKTOP_MIRROR",
          FieldKind::kBooleanDigits},
    Field{"vr.keyboard", "MOCKTAIL_VR_KEYBOARD", FieldKind::kBooleanDigits},
    Field{"vr.hand_pose_source", "MOCKTAIL_VR_HAND_POSE_SOURCE",
          FieldKind::kEnum, 0, 0, "aim grip"},
};

constexpr std::array<Field, 5> kIntegrationBooleanFields{
    Field{"integrations.discord_rpc.enabled",
          "MOCKTAIL_DISCORD_RPC_ENABLED", FieldKind::kBooleanDigits},
    Field{"integrations.discord_rpc.show_place_name",
          "MOCKTAIL_DISCORD_RPC_SHOW_PLACE_NAME", FieldKind::kBooleanDigits},
    Field{"integrations.discord_rpc.show_elapsed_time",
          "MOCKTAIL_DISCORD_RPC_SHOW_ELAPSED_TIME", FieldKind::kBooleanDigits},
    Field{"integrations.discord_rpc.join.enabled",
          "MOCKTAIL_DISCORD_RPC_JOIN_ENABLED", FieldKind::kBooleanDigits},
    Field{"integrations.discord_rpc.join.public_servers_only",
          "MOCKTAIL_DISCORD_RPC_PUBLIC_SERVERS_ONLY",
          FieldKind::kBooleanDigits},
};

constexpr std::array<Field, 9> kLauncherFields{
    Field{"launcher.server_history", "NIGHTCAP_SERVER_HISTORY",
          FieldKind::kBoundedUnsigned, 0,
          static_cast<std::uint32_t>(nightcap::session::kServerHistoryMax)},
    Field{"launcher.after_play", "NIGHTCAP_AFTER_PLAY", FieldKind::kEnum, 0,
          0, "keep minimize close"},
    Field{"launcher.check_servers", "NIGHTCAP_CHECK_SERVERS",
          FieldKind::kBooleanDigits},
    Field{"launcher.reopen_after_game", "NIGHTCAP_REOPEN_AFTER_GAME",
          FieldKind::kBooleanDigits},
    Field{"launcher.open_game_directly", "NIGHTCAP_OPEN_GAME_DIRECTLY",
          FieldKind::kBooleanDigits},
    Field{"launcher.quick_settings", "NIGHTCAP_QUICK_SETTINGS",
          FieldKind::kSettingKeyList},
    Field{"launcher.home_background", "NIGHTCAP_HOME_BACKGROUND",
          FieldKind::kEnum, 0, 0, "nightcap off custom"},
    Field{"launcher.home_background_image", "NIGHTCAP_HOME_BACKGROUND_IMAGE",
          FieldKind::kAbsolutePath},
    Field{"launcher.window_opacity", "NIGHTCAP_WINDOW_OPACITY",
          FieldKind::kBoundedUnsigned, 50, 100},
};

constexpr std::array<Field, 1> kAuthFields{
    Field{"auth.use_libsecret", "MOCKTAIL_USE_LIBSECRET",
          FieldKind::kBooleanDigits},
};

constexpr std::array<Field, 1> kDiscordAppFields{
    Field{"integrations.discord_rpc.app", "MOCKTAIL_DISCORD_APP",
          FieldKind::kEnum, 0, 0, "nightcap roblox"},
};

constexpr std::array<Field, 5> kDiscordRequiredStringFields{
    Field{"integrations.discord_rpc.join.button_label",
          "MOCKTAIL_DISCORD_RPC_JOIN_BUTTON_LABEL",
          FieldKind::kBoundedRequiredString, 0, 32},
    Field{"integrations.discord_rpc.text.browsing",
          "MOCKTAIL_DISCORD_RPC_TEXT_BROWSING",
          FieldKind::kBoundedRequiredString, 0, 128},
    Field{"integrations.discord_rpc.text.joining",
          "MOCKTAIL_DISCORD_RPC_TEXT_JOINING",
          FieldKind::kBoundedRequiredString, 0, 128},
    Field{"integrations.discord_rpc.text.playing",
          "MOCKTAIL_DISCORD_RPC_TEXT_PLAYING",
          FieldKind::kBoundedRequiredString, 0, 128},
    Field{"integrations.discord_rpc.text.unknown_place",
          "MOCKTAIL_DISCORD_RPC_TEXT_UNKNOWN_PLACE",
          FieldKind::kBoundedRequiredString, 0, 128},
};

constexpr std::array<Field, 6> kDiscordOptionalStringFields{
    Field{"integrations.discord_rpc.text.title",
          "MOCKTAIL_DISCORD_RPC_TEXT_TITLE",
          FieldKind::kBoundedOptionalString, 0, 128},
    Field{"integrations.discord_rpc.text.state",
          "MOCKTAIL_DISCORD_RPC_TEXT_STATE",
          FieldKind::kBoundedOptionalString, 0, 128},
    Field{"integrations.discord_rpc.images.large",
          "MOCKTAIL_DISCORD_RPC_IMAGE_LARGE", FieldKind::kBoundedOptionalString, 0,
          512},
    Field{"integrations.discord_rpc.images.large_text",
          "MOCKTAIL_DISCORD_RPC_IMAGE_LARGE_TEXT",
          FieldKind::kBoundedOptionalString, 0, 128},
    Field{"integrations.discord_rpc.images.small",
          "MOCKTAIL_DISCORD_RPC_IMAGE_SMALL", FieldKind::kBoundedOptionalString, 0,
          512},
    Field{"integrations.discord_rpc.images.small_text",
          "MOCKTAIL_DISCORD_RPC_IMAGE_SMALL_TEXT",
          FieldKind::kBoundedOptionalString, 0, 128},
};

// Keys accepted explicitly in ValidateAndMap, including retired keys kept so old
// configs still load. Everything else comes from the tables above, so the list of
// accepted keys cannot drift away from the list of handled keys.
constexpr std::array<Field, 8> kOverlayFields{
    Field{"overlay.update_interval_ms", "NIGHTCAP_OVERLAY_UPDATE_INTERVAL_MS",
          FieldKind::kEnum, 0, 0, "250 500 1000 2000 4000"},
    Field{"overlay.edit_key", "NIGHTCAP_OVERLAY_EDIT_KEY",
          FieldKind::kOverlayEditKey},
    Field{"overlay.keys", "NIGHTCAP_OVERLAY_KEYS", FieldKind::kBooleanOnOff},
    Field{"overlay.keys_style", "NIGHTCAP_OVERLAY_KEYS_STYLE",
          FieldKind::kEnum, 0, 0, "keycaps outline pill"},
    Field{"overlay.keys_preset", "NIGHTCAP_OVERLAY_KEYS_PRESET",
          FieldKind::kEnum, 0, 0, "movement action full"},
    Field{"overlay.keys_mouse", "NIGHTCAP_OVERLAY_KEYS_MOUSE",
          FieldKind::kEnum, 0, 0, "off clicks movement"},
    Field{"overlay.keys_device", "NIGHTCAP_OVERLAY_KEYS_DEVICE",
          FieldKind::kEnum, 0, 0, "auto keys controller"},
    Field{"overlay.keys_controller", "NIGHTCAP_OVERLAY_KEYS_CONTROLLER",
          FieldKind::kEnum, 0, 0, "auto xbox playstation"},
};

constexpr std::array<std::string_view, 30> kHandledKeys{
    "version",
    "device",
    "device.__mapping",
    "device.type",
    "device.platform",
    "device.name",
    "device.manufacturer",
    "device.model",
    "device.brand",
    "device.code",
    "device.sku",
    "device.soc_model",
    "device.touch",
    "device.mouse",
    "device.keyboard",
    "runtime.headless",
    "runtime.roblox_library",
    "appearance.theme",
    "graphics.backend",
    "graphics.frame_rate_limit",
    "graphics.quality",
    "graphics.small_texture_upscale",
    "performance.physics_worker_mode",
    "vr.enabled",
    "vr.mode",
    "vr.frame_rate_limit",
    "vr.srgb",
    "vr.render_scale",
    "vr.world_scale",
    "vr.hand_pitch_offset",
};

template <std::size_t N>
bool Contains(std::string_view key, const std::array<std::string_view, N>& keys) {
  for (const std::string_view candidate : keys) {
    if (candidate == key) return true;
  }
  return false;
}

template <std::size_t N>
bool Contains(std::string_view key, const std::array<Field, N>& fields) {
  for (const Field& field : fields) {
    if (field.yaml == key) return true;
  }
  return false;
}

bool IsKnownKey(std::string_view key) {
  return Contains(key, kHandledKeys) || Contains(key, kGraphicsFields) ||
         Contains(key, kPerformanceFields) ||
         Contains(key, kWindowAndDeviceFields) || Contains(key, kInputFields) ||
         Contains(key, kOverlayFields) ||
         Contains(key, kVRFields) ||
         Contains(key, kIntegrationBooleanFields) ||
         Contains(key, kLauncherFields) ||
         Contains(key, kAuthFields) || Contains(key, kDiscordAppFields) ||
         Contains(key, kDiscordRequiredStringFields) ||
         Contains(key, kDiscordOptionalStringFields) ||
         // Cross-checked as a pair, and the scheme/port rules are the parser's.
         key == "performance.memory_limit_mb" || key == "performance.gamemode" ||
         key == "window.title" || key == "network.use_system_proxy" ||
         key == "network.proxy_host" || key == "network.proxy_port" ||
         key == "network.proxy_scheme" || key == "network.proxy_username" ||
         key == "network.proxy_password" || key == "network.ca_bundle" ||
         key == "input.system_cursor" || key == "input.hardware_cursor" ||
         key == "integrations.discord_rpc.application_id" ||
         // The older overlay rows are read as a group, and their rules live in
         // the parser below rather than in a field table.
         key == "overlay.server_info" || key == "overlay.location" ||
         key == "overlay.location_flag" ||
         key == "overlay.location_offset" || key == "overlay.fps" ||
         key == "overlay.ping" || key == "overlay.position" ||
         // The fork's own server location indicator, retired in favour of the
         // overlay and kept as a legacy alias so old configs still load.
         key == "integrations.server_location_indicator" ||
         // The fork used to expose the small-texture upscale factor here.
         // Upstream owns the setting and files it under graphics, but a config
         // written by an older build still has to load.
         key == "performance.small_texture_upscale" ||
         // Retired with Fleasion: still accepted so old configs load, and
         // ignored.
         key == "integrations.fleasion.enabled" ||
         key == "integrations.fleasion.proxy_mode" ||
         key == "integrations.fleasion.proxy_port" ||
         key == "integrations.fleasion.ca_certificate" ||
         key == "integrations.fleasion.clear_cache_on_launch";
}

// "auto, on, or off" from "auto on off". Used for the two enum kinds so the
// rejection message cannot fall out of step with the accepted values.
std::string LiteralList(std::string_view literals) {
  std::vector<std::string_view> parts;
  std::size_t offset = 0;
  while (offset < literals.size()) {
    const std::size_t end = literals.find(' ', offset);
    parts.push_back(literals.substr(
        offset, end == std::string_view::npos ? std::string_view::npos
                                              : end - offset));
    if (end == std::string_view::npos) break;
    offset = end + 1;
  }
  std::string joined;
  for (std::size_t index = 0; index < parts.size(); ++index) {
    if (index != 0) {
      // "a or b" for two, "a, b, or c" from three on.
      joined += index + 1 == parts.size() ? (index == 1 ? " or " : ", or ")
                                         : ", ";
    }
    joined += parts[index];
  }
  return joined;
}

bool LiteralAllowed(std::string_view literals, std::string_view value) {
  std::size_t offset = 0;
  while (offset < literals.size()) {
    const std::size_t end = literals.find(' ', offset);
    if (literals.substr(offset, end == std::string_view::npos
                                        ? std::string_view::npos
                                        : end - offset) == value) {
      return true;
    }
    if (end == std::string_view::npos) break;
    offset = end + 1;
  }
  return false;
}

bool HasControlBytes(std::string_view value) {
  return std::any_of(value.begin(), value.end(), [](unsigned char byte) {
    return byte < 0x20 || byte == 0x7f;
  });
}

// Validates and writes one key. `serialized` is what goes into the environment,
// which is not always the configured spelling: a boolean becomes 1/0 or on/off
// depending on what the reader expects, and a number is normalised.
bool MapField(const Field& field, std::string_view value, ValueMap* environment,
              std::string* error) {
  const std::string prefix(field.yaml);
  switch (field.kind) {
    case FieldKind::kEnum:
      if (!LiteralAllowed(field.literals, value)) {
        *error = prefix + " must be " + LiteralList(field.literals);
        return false;
      }
      (*environment)[std::string(field.variable)] = std::string(value);
      return true;
    case FieldKind::kBoundedUnsigned: {
      std::uint32_t parsed = 0;
      if (!ParseBoundedUnsigned(value, field.minimum, field.maximum, &parsed)) {
        *error = prefix + " must be " + std::to_string(field.minimum) + " to " +
                 std::to_string(field.maximum);
        return false;
      }
      (*environment)[std::string(field.variable)] = std::string(value);
      return true;
    }
    case FieldKind::kPositiveInt: {
      int parsed = 0;
      if (!ParsePositiveInt(value, &parsed)) {
        *error = prefix + " must be a positive integer";
        return false;
      }
      (*environment)[std::string(field.variable)] = std::to_string(parsed);
      return true;
    }
    case FieldKind::kBooleanDigits:
    case FieldKind::kBooleanOnOff: {
      bool parsed = false;
      if (!ParseBoolean(value, &parsed)) {
        *error = prefix + " must be true or false";
        return false;
      }
      const bool on_off = field.kind == FieldKind::kBooleanOnOff;
      (*environment)[std::string(field.variable)] =
          parsed ? (on_off ? "on" : "1") : (on_off ? "off" : "0");
      return true;
    }
    case FieldKind::kBoundedRequiredString:
    case FieldKind::kBoundedOptionalString: {
      const bool required = field.kind == FieldKind::kBoundedRequiredString;
      if ((required && value.empty()) || value.size() > field.maximum ||
          HasControlBytes(value)) {
        *error = prefix + (required ? " must be non-empty, bounded, and contain"
                                      " no control bytes"
                                    : " must be bounded and contain no control"
                                      " bytes");
        return false;
      }
      (*environment)[std::string(field.variable)] = std::string(value);
      return true;
    }
    case FieldKind::kOverlayEditKey:
      if (!ParseOverlayEditKey(value).has_value()) {
        *error = prefix +
                 " must be off, or a key or mouse button such as f8, left_alt,"
                 " or mouse_4";
        return false;
      }
      (*environment)[std::string(field.variable)] = std::string(value);
      return true;
    case FieldKind::kPassthrough:
      (*environment)[std::string(field.variable)] = std::string(value);
      return true;
    case FieldKind::kSettingKeyList:
      if (value.size() > 512 ||
          value.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_.,") !=
              std::string_view::npos) {
        *error = prefix + " must be setting keys separated by commas";
        return false;
      }
      (*environment)[std::string(field.variable)] = std::string(value);
      return true;
    case FieldKind::kAbsolutePath:
      if (value.empty() || !std::filesystem::path(value).is_absolute()) {
        *error = prefix + " must be an absolute file path";
        return false;
      }
      (*environment)[std::string(field.variable)] = std::string(value);
      return true;
  }
  *error = prefix + " is not a supported configuration key";
  return false;
}

template <std::size_t N>
bool ApplyFields(const std::array<Field, N>& fields,
                 const std::unordered_map<std::string, std::string>& yaml,
                 ValueMap* environment, std::string* error) {
  for (const Field& field : fields) {
    const auto found = yaml.find(std::string(field.yaml));
    if (found == yaml.end()) {
      continue;
    }
    if (!MapField(field, found->second, environment, error)) {
      return false;
    }
  }
  return true;
}

bool IsNumberInRange(std::string_view value, double minimum, double maximum) {
  double parsed = 0;
  const char* end = value.data() + value.size();
  const auto result = std::from_chars(value.data(), end, parsed);
  return result.ec == std::errc() && result.ptr == end && parsed >= minimum &&
         parsed <= maximum;
}

bool ValidateAndMap(const ValueMap& yaml, ValueMap* environment,
                    std::string* error) {
  const auto value =
      [&yaml](std::string_view key) -> std::optional<std::string> {
    const auto found = yaml.find(std::string(key));
    return found == yaml.end() ? std::nullopt
                               : std::optional<std::string>(found->second);
  };
  for (const auto& [key, ignored] : yaml) {
    if (!IsKnownKey(key)) {
      *error = "unknown runtime configuration key: " + key;
      return false;
    }
  }

  if (const auto version = value("version");
      version.has_value() && *version != "1") {
    *error = "unsupported runtime configuration version: " + *version;
    return false;
  }
  const auto scalar_device = value("device");
  const bool detailed_device = value("device.__mapping").has_value();
  const auto detailed_type = value("device.type");
  if (detailed_device && !detailed_type.has_value()) {
    *error = "device.type is required for detailed device configuration";
    return false;
  }
  const std::optional<std::string> selected_device =
      scalar_device.has_value() ? scalar_device : detailed_type;
  if (selected_device.has_value()) {
    if (FindDeviceProfile(*selected_device) == nullptr) {
      *error =
          "device must be pc, mobile, console, pc-windows-11, "
          "mobile-pixel-7, or console-ps5";
      return false;
    }
    if (value("input.touch_enabled").has_value() ||
        value("compatibility.desktop_playability").has_value()) {
      *error =
          "device cannot be combined with input.touch_enabled or "
          "compatibility.desktop_playability";
      return false;
    }
    (*environment)["MOCKTAIL_DEVICE_PROFILE"] = *selected_device;
  }
  if (detailed_device) {
    struct StringField {
      std::string_view yaml;
      std::string_view variable;
      std::size_t maximum;
    };
    for (const StringField& field : {
             StringField{"device.platform", "MOCKTAIL_DEVICE_PLATFORM_NAME",
                         128},
             {"device.name", "MOCKTAIL_DEVICE_NAME", 128},
             {"device.manufacturer", "MOCKTAIL_DEVICE_MANUFACTURER", 128},
             {"device.model", "MOCKTAIL_DEVICE_MODEL", 128},
             {"device.brand", "MOCKTAIL_DEVICE_BRAND", 64},
             {"device.code", "MOCKTAIL_DEVICE_CODE", 64},
             {"device.sku", "MOCKTAIL_DEVICE_SKU", 64},
             {"device.soc_model", "MOCKTAIL_DEVICE_SOC_MODEL", 128},
         }) {
      const std::optional<std::string> configured = value(field.yaml);
      if (!configured.has_value()) {
        continue;
      }
      if (!IsValidDeviceProfileValue(*configured, field.maximum)) {
        *error = std::string(field.yaml) +
                 " must be non-empty, bounded, and contain no control bytes";
        return false;
      }
      (*environment)[std::string(field.variable)] = *configured;
    }
    for (const auto& [key, variable] : {
             std::pair<std::string_view, std::string_view>(
                 "device.touch", "MOCKTAIL_TOUCH_MODE"),
             {"device.mouse", "MOCKTAIL_MOUSE_MODE"},
             {"device.keyboard", "MOCKTAIL_KEYBOARD_MODE"},
         }) {
      const std::optional<std::string> configured = value(key);
      if (!configured.has_value()) {
        continue;
      }
      bool parsed = false;
      if (!ParseBoolean(*configured, &parsed)) {
        *error = std::string(key) + " must be true or false";
        return false;
      }
      (*environment)[std::string(variable)] = parsed ? "on" : "off";
    }
  }
  if (const auto headless = value("runtime.headless"); headless.has_value()) {
    bool parsed = false;
    if (!ParseBoolean(*headless, &parsed)) {
      *error = "runtime.headless must be true or false";
      return false;
    }
    (*environment)["MOCKTAIL_HEADLESS"] = parsed ? "1" : "0";
  }
  if (const auto library = value("runtime.roblox_library");
      library.has_value()) {
    if (library->empty()) {
      *error = "runtime.roblox_library must not be empty";
      return false;
    }
    (*environment)["ROBLOX_LIB_PATH"] = *library;
  }
  if (const auto theme = value("appearance.theme"); theme.has_value()) {
    if (*theme != "roblox" && *theme != "system" && *theme != "light" &&
        *theme != "dark") {
      *error = "appearance.theme must be roblox, system, light, or dark";
      return false;
    }
    (*environment)["MOCKTAIL_THEME"] = *theme;
  }
  // The file only sets MOCKTAIL_VR_MODE, so --vr and --no-vr
  // (MOCKTAIL_VR_ENABLED) always win over it.
  const auto enabled = value("vr.enabled");
  const auto mode = value("vr.mode");
  if (enabled.has_value() && mode.has_value()) {
    *error = "set either vr.mode or vr.enabled, not both";
    return false;
  }
  if (enabled.has_value()) {
    bool parsed = false;
    if (!ParseBoolean(*enabled, &parsed)) {
      *error = "vr.enabled must be true or false";
      return false;
    }
    (*environment)["MOCKTAIL_VR_MODE"] = parsed ? "on" : "off";
  }
  if (mode.has_value()) {
    if (*mode != "on" && *mode != "off" && *mode != "auto") {
      *error = "vr.mode must be on, off, or auto";
      return false;
    }
    (*environment)["MOCKTAIL_VR_MODE"] = *mode;
  }
  if (const auto frame_rate = value("vr.frame_rate_limit");
      frame_rate.has_value()) {
    if (!ParseFrameRatePolicy(*frame_rate).valid()) {
      *error = "vr.frame_rate_limit is not supported: " + *frame_rate;
      return false;
    }
    (*environment)["MOCKTAIL_VR_FRAME_RATE_LIMIT"] = *frame_rate;
  }
  if (const auto srgb = value("vr.srgb"); srgb.has_value()) {
    if (*srgb != "auto" && *srgb != "true" && *srgb != "false") {
      *error = "vr.srgb must be auto, true, or false";
      return false;
    }
    (*environment)["MOCKTAIL_VR_SRGB"] =
        *srgb == "auto" ? "auto" : *srgb == "true" ? "1" : "0";
  }
  struct VrNumber {
    std::string_view key;
    std::string_view variable;
    double minimum;
    double maximum;
  };
  for (const VrNumber& option : {
           VrNumber{"vr.render_scale", "MOCKTAIL_VR_RENDER_SCALE",
                    kMinimumVrRenderScale, kMaximumVrRenderScale},
           {"vr.world_scale", "MOCKTAIL_VR_WORLD_SCALE", kMinimumVrWorldScale,
            kMaximumVrWorldScale},
           {"vr.hand_pitch_offset", "MOCKTAIL_VR_HAND_PITCH_OFFSET",
            -kMaximumVrHandPitchOffset, kMaximumVrHandPitchOffset},
       }) {
    const std::optional<std::string> configured = value(option.key);
    if (!configured.has_value()) {
      continue;
    }
    if (!IsNumberInRange(*configured, option.minimum, option.maximum)) {
      char range[64];
      std::snprintf(range, sizeof(range), " must be a number from %g to %g",
                    option.minimum, option.maximum);
      *error = std::string(option.key) + range;
      return false;
    }
    (*environment)[std::string(option.variable)] = *configured;
  }
  if (const auto legacy = value("overlay.server_info"); legacy.has_value()) {
    if (*legacy != "off" && *legacy != "notice" && *legacy != "always") {
      *error = "overlay.server_info must be off, notice, or always";
      return false;
    }
    if (*legacy != "off" && !value("overlay.location").has_value()) {
      (*environment)["MOCKTAIL_OVERLAY_LOCATION"] = "on";
    }
  }
  for (const auto& [key, variable] :
       {std::pair{"overlay.location", "MOCKTAIL_OVERLAY_LOCATION"},
        std::pair{"overlay.location_flag", "NIGHTCAP_OVERLAY_LOCATION_FLAG"},
        std::pair{"overlay.fps", "MOCKTAIL_OVERLAY_FPS"},
        std::pair{"overlay.ping", "MOCKTAIL_OVERLAY_PING"}}) {
    if (const auto shown = value(key); shown.has_value()) {
      bool parsed = false;
      if (!ParseBoolean(*shown, &parsed)) {
        *error = std::string(key) + " must be true or false";
        return false;
      }
      (*environment)[variable] = parsed ? "on" : "off";
    }
  }
  // This fork's own server location indicator is retired: the overlay does the
  // same job. A config that still has the old switch keeps loading, and the
  // switch becomes the overlay's own.
  if (const auto retired = value("integrations.server_location_indicator");
      retired.has_value()) {
    bool parsed = false;
    if (!ParseBoolean(*retired, &parsed)) {
      *error = "integrations.server_location_indicator must be true or false";
      return false;
    }
    if (parsed && !value("overlay.location").has_value()) {
      (*environment)["MOCKTAIL_OVERLAY_LOCATION"] = "on";
    }
  }
  if (const auto position = value("overlay.position"); position.has_value()) {
    if (!ParseOverlayPosition(*position).has_value()) {
      *error =
          "overlay.position must be top_center, top_right, bottom_left, "
          "bottom_center, or bottom_right";
      return false;
    }
    (*environment)["MOCKTAIL_OVERLAY_POSITION"] = *position;
  }
  if (const auto offset = value("overlay.location_offset"); offset.has_value()) {
    if (!ParseOverlayLocationOffset(*offset).has_value()) {
      *error = "overlay.location_offset must be a whole number from 0 to " +
               std::to_string(kMaximumOverlayLocationOffset);
      return false;
    }
    (*environment)["MOCKTAIL_OVERLAY_LOCATION_OFFSET"] = *offset;
  }
  if (const auto backend = value("graphics.backend"); backend.has_value()) {
    if (RuntimeConfig::ParseGraphicsBackend(*backend) ==
        GraphicsBackend::kUnknown) {
      *error = "graphics.backend is not supported: " + *backend;
      return false;
    }
    (*environment)["MOCKTAIL_GRAPHICS_BACKEND"] = *backend;
  }
  if (const auto frame_rate = value("graphics.frame_rate_limit");
      frame_rate.has_value()) {
    if (!ParseFrameRatePolicy(*frame_rate).valid()) {
      *error = "graphics.frame_rate_limit is not supported: " + *frame_rate;
      return false;
    }
    (*environment)["MOCKTAIL_FRAME_RATE_LIMIT"] = *frame_rate;
  }
  if (!ApplyFields(kGraphicsFields, yaml, environment, error)) {
    return false;
  }
  if (!ApplyFields(kPerformanceFields, yaml, environment, error)) {
    return false;
  }
  // `graphics.small_texture_upscale` is retired: old configs load and the
  // value is ignored. The fork's `performance.small_texture_upscale` alias
  // is retired the same way.
  if (const auto physics_worker_mode = value("performance.physics_worker_mode");
      physics_worker_mode.has_value()) {
    PhysicsWorkerMode parsed = PhysicsWorkerMode::kAuto;
    if (!ParsePhysicsWorkerMode(*physics_worker_mode, &parsed)) {
      *error =
          "performance.physics_worker_mode must be auto, latency, or "
          "throughput";
      return false;
    }
    (*environment)["MOCKTAIL_PHYSICS_WORKER_MODE"] =
        std::string(PhysicsWorkerModeName(parsed));
  }
  if (const auto memory_limit = value("performance.memory_limit_mb");
      memory_limit.has_value()) {
    const PerformancePolicy parsed = ParsePerformancePolicy("0", *memory_limit);
    if (!parsed.memory_limit_valid) {
      *error = "performance.memory_limit_mb must be a non-negative integer";
      return false;
    }
    (*environment)["MOCKTAIL_MEMORY_LIMIT_MB"] =
        std::to_string(parsed.memory_limit_mb);
  }
  if (const auto game_mode = value("performance.gamemode");
      game_mode.has_value()) {
    GameModePolicy parsed = GameModePolicy::kAuto;
    if (!ParseGameModePolicy(*game_mode, &parsed)) {
      *error = "performance.gamemode must be auto, on, or off";
      return false;
    }
    (*environment)["MOCKTAIL_GAMEMODE"] = GameModePolicyName(parsed);
  }

  if (!ApplyFields(kWindowAndDeviceFields, yaml, environment, error)) {
    return false;
  }
  if (const auto title = value("window.title"); title.has_value()) {
    if (title->empty()) {
      *error = "window.title must not be empty";
      return false;
    }
    (*environment)["MOCKTAIL_WIN_TITLE"] = *title;
  }
  if (!ApplyFields(kInputFields, yaml, environment, error)) {
    return false;
  }
  if (!ApplyFields(kOverlayFields, yaml, environment, error)) {
    return false;
  }
  if (!ApplyFields(kVRFields, yaml, environment, error)) {
    return false;
  }
  if (const auto system_cursor = value("input.system_cursor");
      system_cursor.has_value()) {
    bool parsed = false;
    if (!ParseBoolean(*system_cursor, &parsed)) {
      *error = "input.system_cursor must be true or false";
      return false;
    }
    (*environment)["MOCKTAIL_SYSTEM_CURSOR"] = parsed ? "on" : "off";
  }
  if (const auto hardware_cursor = value("input.hardware_cursor");
      hardware_cursor.has_value()) {
    bool parsed = false;
    if (!ParseBoolean(*hardware_cursor, &parsed)) {
      *error = "input.hardware_cursor must be true or false";
      return false;
    }
    (*environment)["MOCKTAIL_HARDWARE_CURSOR"] = parsed ? "on" : "off";
  }
  if (!ApplyFields(kLauncherFields, yaml, environment, error)) {
    return false;
  }
  const auto proxy_host = value("network.proxy_host");
  const auto proxy_port = value("network.proxy_port");
  const auto proxy_scheme = value("network.proxy_scheme");
  const auto proxy_username = value("network.proxy_username");
  const auto proxy_password = value("network.proxy_password");
  bool use_system_proxy = false;
  if (const auto system_proxy = value("network.use_system_proxy");
      system_proxy.has_value()) {
    if (!ParseBoolean(*system_proxy, &use_system_proxy)) {
      *error = "network.use_system_proxy must be true or false";
      return false;
    }
    (*environment)["MOCKTAIL_USE_SYSTEM_PROXY"] =
        use_system_proxy ? "1" : "0";
  }
  if (proxy_host.has_value() != proxy_port.has_value() ||
      (proxy_scheme.has_value() && !proxy_host.has_value())) {
    *error =
        "network.proxy_host and network.proxy_port must be configured together";
    return false;
  }
  if (use_system_proxy && proxy_host.has_value()) {
    *error = "network.use_system_proxy cannot be combined with a fixed proxy";
    return false;
  }
  if (proxy_username.has_value() != proxy_password.has_value() ||
      (proxy_username.has_value() &&
       (!proxy_host.has_value() || proxy_username->empty()))) {
    *error = "proxy_username and proxy_password require a fixed proxy "
             "and must be configured together with a nonempty username";
    return false;
  }
  if (proxy_host.has_value()) {
    const auto proxy = ParseNetworkProxyConfig(
        *proxy_host, *proxy_port, proxy_scheme.value_or("http"),
        proxy_username.value_or(""), proxy_password.value_or(""));
    if (!proxy.has_value()) {
      *error =
          "network proxy must use a valid host without a scheme, a port "
          "from 1 to 65535, an HTTP or SOCKS5 scheme, and valid credentials";
      return false;
    }
    (*environment)["MOCKTAIL_HTTP_PROXY_HOST"] = *proxy_host;
    (*environment)["MOCKTAIL_HTTP_PROXY_PORT"] = *proxy_port;
    (*environment)["MOCKTAIL_HTTP_PROXY_SCHEME"] = proxy->scheme;
    (*environment)["MOCKTAIL_HTTP_PROXY_USERNAME"] = proxy->username;
    (*environment)["MOCKTAIL_HTTP_PROXY_PASSWORD"] = proxy->password;
  }
  if (const auto ca_bundle = value("network.ca_bundle");
      ca_bundle.has_value()) {
    const std::filesystem::path path(*ca_bundle);
    if (ca_bundle->empty() || !path.is_absolute()) {
      *error = "network.ca_bundle must be an absolute file path";
      return false;
    }
    (*environment)["MOCKTAIL_CA_BUNDLE"] = *ca_bundle;
  }
  if (!ApplyFields(kAuthFields, yaml, environment, error)) {
    return false;
  }
  if (!ApplyFields(kIntegrationBooleanFields, yaml, environment, error)) {
    return false;
  }
  if (!ApplyFields(kDiscordAppFields, yaml, environment, error)) {
    return false;
  }
  if (const auto application_id =
          value("integrations.discord_rpc.application_id");
      application_id.has_value()) {
    if (application_id->size() < 17 || application_id->size() > 20 ||
        !std::all_of(application_id->begin(), application_id->end(),
                     [](unsigned char byte) {
                       return byte >= '0' && byte <= '9';
                     })) {
      *error = "integrations.discord_rpc.application_id must be a Discord "
               "snowflake";
      return false;
    }
    (*environment)["MOCKTAIL_DISCORD_APPLICATION_ID"] = *application_id;
  }
  if (!ApplyFields(kDiscordRequiredStringFields, yaml, environment, error)) {
    return false;
  }
  // Presence fields may be empty: an empty value hides that field.
  if (!ApplyFields(kDiscordOptionalStringFields, yaml, environment, error)) {
    return false;
  }
  return true;
}

bool ParseYaml(std::string_view contents, const std::string& source,
               ValueMap* values, bool* loaded, std::string* error);

bool LoadYaml(const std::filesystem::path& path, ValueMap* values, bool* loaded,
              std::string* error) {
  const int descriptor = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (descriptor < 0) {
    if (errno == ENOENT) {
      *loaded = false;
      return true;
    }
    *error = "cannot open runtime configuration: " + path.string();
    return false;
  }

  struct stat metadata = {};
  if (fstat(descriptor, &metadata) != 0 || !S_ISREG(metadata.st_mode) ||
      metadata.st_size < 0 ||
      static_cast<std::uintmax_t>(metadata.st_size) >
          kMaximumRuntimeConfigBytes) {
    (void)close(descriptor);
    *error =
        "runtime configuration must be a regular file no larger than 1 MiB";
    return false;
  }

  std::string contents;
  contents.reserve(static_cast<std::size_t>(metadata.st_size));
  std::array<char, 16U * 1024U> buffer = {};
  while (true) {
    const ssize_t bytes = read(descriptor, buffer.data(), buffer.size());
    if (bytes == 0) {
      break;
    }
    if (bytes < 0) {
      if (errno == EINTR) {
        continue;
      }
      (void)close(descriptor);
      *error = "cannot read runtime configuration: " + path.string();
      return false;
    }
    if (contents.size() + static_cast<std::size_t>(bytes) >
        kMaximumRuntimeConfigBytes) {
      (void)close(descriptor);
      *error = "runtime configuration exceeds 1 MiB";
      return false;
    }
    contents.append(buffer.data(), static_cast<std::size_t>(bytes));
  }
  if (close(descriptor) != 0) {
    *error = "cannot close runtime configuration: " + path.string();
    return false;
  }
  return ParseYaml(contents, path.string(), values, loaded, error);
}

bool ParseYaml(std::string_view contents, const std::string& source,
               ValueMap* values, bool* loaded, std::string* error) {
  yaml_parser_t parser;
  if (!yaml_parser_initialize(&parser)) {
    *error = "cannot initialize YAML parser";
    return false;
  }
  yaml_document_t document;
  yaml_parser_set_input_string(
      &parser, reinterpret_cast<const unsigned char*>(contents.data()),
      contents.size());
  const bool parsed = yaml_parser_load(&parser, &document) != 0;
  if (!parsed) {
    *error = "invalid YAML in " + source;
    yaml_parser_delete(&parser);
    return false;
  }
  yaml_node_t* root = yaml_document_get_root_node(&document);
  bool valid = true;
  if (root == nullptr || root->type != YAML_MAPPING_NODE) {
    *error = "runtime configuration root must be a mapping";
    valid = false;
  } else {
    std::unordered_set<std::string> top_level_keys;
    for (yaml_node_pair_t* pair = root->data.mapping.pairs.start;
         valid && pair != root->data.mapping.pairs.top; ++pair) {
      const yaml_node_t* key_node =
          yaml_document_get_node(&document, pair->key);
      const yaml_node_t* value_node =
          yaml_document_get_node(&document, pair->value);
      const std::string key = Scalar(key_node);
      if (key.empty() || !top_level_keys.insert(key).second) {
        *error = "runtime configuration has an empty or duplicate key";
        valid = false;
      } else if (key == "version") {
        if (value_node == nullptr || value_node->type != YAML_SCALAR_NODE) {
          *error = "version must be a scalar";
          valid = false;
        } else {
          (*values)["version"] = Scalar(value_node);
        }
      } else if (key == "device") {
        if (value_node != nullptr && value_node->type == YAML_SCALAR_NODE) {
          (*values)["device"] = Scalar(value_node);
        } else if (value_node != nullptr &&
                   value_node->type == YAML_MAPPING_NODE) {
          (*values)["device.__mapping"] = "true";
          valid = ReadMapping(&document, value_node, key, values, error);
        } else {
          *error = "device must be a preset scalar or detailed mapping";
          valid = false;
        }
      } else if (key == "runtime" || key == "appearance" || key == "auth" ||
                 key == "vr" || key == "graphics" || key == "performance" ||
                 key == "audio" || key == "window" || key == "input" ||
                 key == "compatibility" || key == "network" ||
                 key == "overlay" || key == "assets" || key == "launcher") {
        valid = ReadMapping(&document, value_node, key, values, error);
      } else if (key == "integrations") {
        valid = ReadNestedMapping(&document, value_node, key, 2, values, error);
      }
      // Other top-level sections are owned by subsystems such as the
      // updater. This loader ignores rather than misparses them.
    }
  }
  yaml_document_delete(&document);
  yaml_parser_delete(&parser);
  *loaded = valid;
  return valid;
}

std::string FrameRateValue(const FrameRatePolicy& policy) {
  if (policy.mode == FrameRateLimitMode::kUnmanaged) {
    return "-1";
  }
  if (policy.mode == FrameRateLimitMode::kUnlimited) {
    return "unlimited";
  }
  if (policy.mode == FrameRateLimitMode::kFixed) {
    return std::to_string(policy.fixed_fps);
  }
  return "display";
}

bool SetEnvironmentValue(const char* name, const std::string& value,
                         std::string* error) {
  if (setenv(name, value.c_str(), 1) == 0) {
    return true;
  }
  if (error != nullptr) {
    *error = std::string("cannot export resolved runtime setting: ") + name;
  }
  return false;
}

bool UnsetEnvironmentValue(const char* name, std::string* error) {
  if (unsetenv(name) == 0) {
    return true;
  }
  if (error != nullptr) {
    *error = std::string("cannot clear resolved runtime setting: ") + name;
  }
  return false;
}

RuntimeConfigLoadResult Resolve(const Environment& environment, ValueMap yaml,
                                RuntimeConfigLoadResult result) {
  ValueMap fallback;
  std::string error;
  while (!yaml.empty() && !ValidateAndMap(yaml, &fallback, &error)) {
    // Leave out only the key the error names: an unknown key, or a value this
    // build rejects. An error naming no single key, such as a bad proxy, still
    // fails, so a setting is never dropped to satisfy a rule between keys.
    // The version is never left out: a newer file format must not half-load.
    // device.__mapping is the loader's own marker, not a key in the file.
    std::optional<std::string> culprit;
    for (const auto& [key, ignored] : yaml) {
      if (key == "version" || key == "device.__mapping") continue;
      const std::string unknown = ": " + key;
      if (error.rfind(key + " ", 0) == 0 ||
          (error.size() > unknown.size() &&
           error.compare(error.size() - unknown.size(), unknown.size(),
                         unknown) == 0)) {
        culprit = key;
        break;
      }
    }
    if (!culprit.has_value()) {
      result.error = error;
      return result;
    }
    result.ignored.push_back(
        {*culprit, error,
         error.rfind("unknown runtime configuration key: ", 0) == 0,
         yaml.at(*culprit)});
    yaml.erase(*culprit);
    fallback.clear();
    error.clear();
  }
  // The older name for MOCKTAIL_VR_WORLD_SCALE overrides vr.world_scale too.
  if (environment.Get("MOCKTAIL_VR_EYE_OFFSET_SCALE").has_value() &&
      !environment.Get("MOCKTAIL_VR_WORLD_SCALE").has_value()) {
    fallback.erase("MOCKTAIL_VR_WORLD_SCALE");
  }
  const LayeredEnvironment layered(environment, std::move(fallback));
  result.config = RuntimeConfig::FromEnvironment(layered);
  if (!result.config.frame_rate().valid()) {
    result.error = "frame-rate policy is invalid";
  } else if (!result.config.vr_frame_rate().valid()) {
    result.error = "VR frame-rate policy is invalid";
  } else if (!result.config.vr_valid()) {
    result.error = "VR configuration is invalid: MOCKTAIL_VR_ENABLED must be "
                   "1/0, true/false, or on/off, and MOCKTAIL_VR_MODE on, off, "
                   "or auto";
  } else if (!result.config.device_profile_valid()) {
    result.error = "device profile is invalid";
  } else if (!result.config.input_capabilities().touch_enabled &&
             !result.config.input_capabilities().mouse_enabled &&
             !result.config.input_capabilities().keyboard_enabled) {
    result.error = "device must expose at least one usable input capability";
  } else if (result.config.graphics_backend() == GraphicsBackend::kUnknown) {
    result.error = "graphics backend is invalid";
  } else if (!result.config.theme_mode_valid()) {
    result.error = "theme mode is invalid";
  } else if (!result.config.audio_buffer_valid()) {
    result.error = "audio buffer size is invalid";
  } else if (!result.config.overlay().valid) {
    result.error = "overlay settings are invalid";
  } else if (!result.config.window().high_dpi_valid) {
    result.error = "window high-DPI policy is invalid";
  } else if (!result.config.window().close_on_leave_valid) {
    result.error = "window close-on-leave policy is invalid";
  } else if (!result.config.window().exclusive_fullscreen_valid) {
    result.error = "window exclusive-fullscreen policy is invalid";
  } else if (!result.config.input_capabilities().pump_hz_valid) {
    result.error = "input pump rate must be 60 to 360 Hz";
  } else if (result.config.vsync_mode() != "auto" &&
             result.config.vsync_mode() != "on" &&
             result.config.vsync_mode() != "off") {
    result.error = "VSync policy is invalid";
  } else if (!RuntimeConfig::IsValidPresentMode(result.config.present_mode())) {
    result.error =
        "graphics.present_mode must be auto, fifo, mailbox, or immediate";
  } else if (!result.config.audio_output_device_valid()) {
    result.error = "audio output device is invalid";
  } else if (!result.config.audio_input_device_valid()) {
    result.error = "audio input device is invalid";
  } else if (!result.config.performance().memory_limit_valid) {
    result.error = "memory-limit policy is invalid";
  } else if (!result.config.performance().game_mode_valid) {
    result.error = "GameMode policy is invalid";
  } else if (!result.config.performance().physics_worker_mode_valid) {
    result.error = "physics worker policy is invalid";
  } else if (!result.config.ca_bundle_valid()) {
    result.error = "CA bundle path is invalid";
  } else if (!result.config.discord_rpc_valid()) {
    result.error = "Discord Rich Presence configuration is invalid";
  }
  return result;
}

}  // namespace

RuntimeConfigLoadResult LoadRuntimeConfig(
    const Environment& environment, const std::filesystem::path& config_file) {
  RuntimeConfigLoadResult result;
  ValueMap yaml;
  if (!LoadYaml(config_file, &yaml, &result.file_loaded, &result.error)) {
    return result;
  }
  return Resolve(environment, std::move(yaml), std::move(result));
}

RuntimeConfigLoadResult LoadRuntimeConfigText(const Environment& environment,
                                              std::string_view text) {
  RuntimeConfigLoadResult result;
  ValueMap yaml;
  if (!ParseYaml(text, "runtime configuration text", &yaml,
                 &result.file_loaded, &result.error)) {
    return result;
  }
  return Resolve(environment, std::move(yaml), std::move(result));
}

bool ExportRuntimeConfigEnvironment(const RuntimeConfig& config,
                                    std::string* error) {
  if (!config.vr_valid()) {
    if (error != nullptr) *error = "cannot export an invalid VR configuration";
    return false;
  }
  if (!RuntimeConfig::IsValidPresentMode(config.present_mode())) {
    if (error != nullptr) *error = "cannot export an invalid present mode";
    return false;
  }
  if (!config.device_profile_valid()) {
    if (error != nullptr) {
      *error = "cannot export an invalid device profile";
    }
    return false;
  }
  if (!config.audio_output_device_valid()) {
    if (error != nullptr) {
      *error = "cannot export an invalid audio output device";
    }
    return false;
  }
  if (!config.audio_input_device_valid()) {
    if (error != nullptr) {
      *error = "cannot export an invalid audio input device";
    }
    return false;
  }
  if (!config.performance().memory_limit_valid) {
    if (error != nullptr) {
      *error = "cannot export an invalid memory-limit policy";
    }
    return false;
  }
  if (!config.performance().game_mode_valid) {
    if (error != nullptr) {
      *error = "cannot export an invalid GameMode policy";
    }
    return false;
  }
  if (!config.performance().physics_worker_mode_valid) {
    if (error != nullptr) {
      *error = "cannot export an invalid physics worker policy";
    }
    return false;
  }
  if (!config.ca_bundle_valid()) {
    if (error != nullptr) {
      *error = "cannot export an invalid CA bundle path";
    }
    return false;
  }
  if (!config.discord_rpc_valid()) {
    if (error != nullptr) {
      *error = "cannot export an invalid Discord Rich Presence policy";
    }
    return false;
  }
  const DeviceProfile& device = config.device_profile();
  const bool base_exported =
      SetEnvironmentValue("MOCKTAIL_HEADLESS", config.headless() ? "1" : "0",
                          error) &&
      SetEnvironmentValue("MOCKTAIL_VR_ENABLED", config.vr_enabled() ? "1" : "0",
                          error) &&
      SetEnvironmentValue("MOCKTAIL_DEVICE_PROFILE", std::string(device.name),
                          error) &&
      SetEnvironmentValue("MOCKTAIL_DEVICE_CLASS",
                          std::string(DeviceClassName(device.device_class)),
                          error) &&
      SetEnvironmentValue("MOCKTAIL_DEVICE_PLATFORM_NAME",
                          std::string(device.platform_name), error) &&
      SetEnvironmentValue("MOCKTAIL_DEVICE_NAME",
                          std::string(device.display_name), error) &&
      SetEnvironmentValue("MOCKTAIL_DEVICE_MANUFACTURER",
                          std::string(device.manufacturer), error) &&
      SetEnvironmentValue("MOCKTAIL_DEVICE_MODEL", std::string(device.model),
                          error) &&
      SetEnvironmentValue("MOCKTAIL_DEVICE_BRAND", std::string(device.brand),
                          error) &&
      SetEnvironmentValue("MOCKTAIL_DEVICE_CODE",
                          std::string(device.device_code), error) &&
      SetEnvironmentValue("MOCKTAIL_DEVICE_SKU", std::string(device.device_sku),
                          error) &&
      SetEnvironmentValue("MOCKTAIL_DEVICE_SOC_MODEL",
                          std::string(device.soc_model), error) &&
      SetEnvironmentValue("ROBLOX_LIB_PATH",
                          config.roblox_library_path().string(), error) &&
      SetEnvironmentValue("MOCKTAIL_GRAPHICS_BACKEND",
                          config.graphics_backend_name(), error) &&
      SetEnvironmentValue("MOCKTAIL_THEME", config.theme_mode(), error) &&
      SetEnvironmentValue("MOCKTAIL_OVERLAY_LOCATION",
                          config.overlay().location ? "on" : "off", error) &&
      SetEnvironmentValue("NIGHTCAP_OVERLAY_LOCATION_FLAG",
                          config.overlay().location_flag ? "on" : "off",
                          error) &&
      SetEnvironmentValue(
          "MOCKTAIL_OVERLAY_LOCATION_OFFSET",
          std::to_string(config.overlay().location_offset), error) &&
      SetEnvironmentValue("MOCKTAIL_OVERLAY_FPS",
                          config.overlay().fps ? "on" : "off", error) &&
      SetEnvironmentValue("MOCKTAIL_OVERLAY_PING",
                          config.overlay().ping ? "on" : "off", error) &&
      SetEnvironmentValue("MOCKTAIL_OVERLAY_POSITION",
                          std::string(OverlayPositionName(
                              config.overlay().position)),
                          error) &&
      SetEnvironmentValue(
          "NIGHTCAP_OVERLAY_UPDATE_INTERVAL_MS",
          std::to_string(config.overlay().update_interval_ms), error) &&
      SetEnvironmentValue(
          "NIGHTCAP_OVERLAY_EDIT_KEY",
          std::string(OverlayEditKeyName(config.overlay().edit_key)), error) &&
      SetEnvironmentValue("NIGHTCAP_OVERLAY_KEYS",
                          config.overlay().keys ? "on" : "off", error) &&
      SetEnvironmentValue(
          "NIGHTCAP_OVERLAY_KEYS_STYLE",
          std::string(NameFor(kOverlayKeyStyles, config.overlay().keys_style)),
          error) &&
      SetEnvironmentValue("NIGHTCAP_OVERLAY_KEYS_PRESET",
                          std::string(NameFor(kOverlayKeyPresets,
                                              config.overlay().keys_preset)),
                          error) &&
      SetEnvironmentValue(
          "NIGHTCAP_OVERLAY_KEYS_MOUSE",
          std::string(NameFor(kOverlayKeyMouse, config.overlay().keys_mouse)),
          error) &&
      SetEnvironmentValue("NIGHTCAP_OVERLAY_KEYS_DEVICE",
                          std::string(NameFor(kOverlayKeyDevices,
                                              config.overlay().keys_device)),
                          error) &&
      SetEnvironmentValue("NIGHTCAP_OVERLAY_KEYS_CONTROLLER",
                          std::string(NameFor(kOverlayKeyControllers,
                                              config.overlay().keys_controller)),
                          error) &&
      SetEnvironmentValue("MOCKTAIL_WIN_WIDTH",
                          std::to_string(config.window().width), error) &&
      SetEnvironmentValue("MOCKTAIL_WIN_HEIGHT",
                          std::to_string(config.window().height), error) &&
      SetEnvironmentValue("MOCKTAIL_WIN_TITLE", config.window().title, error) &&
      SetEnvironmentValue("MOCKTAIL_WIN_HIGH_DPI",
                          config.window().high_dpi ? "1" : "0", error) &&
      SetEnvironmentValue("MOCKTAIL_WIN_CLOSE_ON_LEAVE",
                          config.window().close_on_leave ? "1" : "0", error) &&
      SetEnvironmentValue("MOCKTAIL_WIN_EXCLUSIVE_FULLSCREEN",
                          config.window().exclusive_fullscreen ? "1" : "0",
                          error) &&
      SetEnvironmentValue(
          "MOCKTAIL_TOUCH_MODE",
          config.input_capabilities().touch_enabled ? "on" : "off", error) &&
      SetEnvironmentValue(
          "MOCKTAIL_MOUSE_MODE",
          config.input_capabilities().mouse_enabled ? "on" : "off", error) &&
      SetEnvironmentValue(
          "MOCKTAIL_KEYBOARD_MODE",
          config.input_capabilities().keyboard_enabled ? "on" : "off", error) &&
      SetEnvironmentValue("MOCKTAIL_RAW_MOUSE",
                          config.input_capabilities().raw_mouse ? "on" : "off",
                          error) &&
      SetEnvironmentValue(
          "NIGHTCAP_ANTI_AFK",
          config.input_capabilities().anti_afk ? "on" : "off", error) &&
      SetEnvironmentValue(
          "MOCKTAIL_SYSTEM_CURSOR",
          config.input_capabilities().system_cursor ? "on" : "off", error) &&
      SetEnvironmentValue(
          "MOCKTAIL_HARDWARE_CURSOR",
          config.input_capabilities().hardware_cursor ? "on" : "off", error) &&
      SetEnvironmentValue("MOCKTAIL_INPUT_PUMP_HZ",
                          std::to_string(config.input_capabilities().pump_hz),
                          error) &&
      SetEnvironmentValue(
          "MOCKTAIL_CONTROLLER_DEADZONE",
          std::to_string(config.input_capabilities().controller_deadzone),
          error) &&
      SetEnvironmentValue("NIGHTCAP_SERVER_HISTORY",
                          std::to_string(config.server_history()), error) &&
      SetEnvironmentValue("NIGHTCAP_OPEN_GAME_DIRECTLY",
                          config.open_game_directly() ? "1" : "0", error) &&
      SetEnvironmentValue("MOCKTAIL_DESKTOP_PLAYABILITY",
                          config.desktop_playability() ? "1" : "0", error) &&
      SetEnvironmentValue("MOCKTAIL_FRAME_RATE_LIMIT",
                          FrameRateValue(config.frame_rate()), error) &&
      SetEnvironmentValue("MOCKTAIL_VR_FRAME_RATE_LIMIT",
                          FrameRateValue(config.vr_frame_rate()), error) &&
      SetEnvironmentValue("MOCKTAIL_VR_ANTI_ALIASING",
                          config.vr_anti_aliasing(), error) &&
      SetEnvironmentValue("MOCKTAIL_VR_SPATIAL_TOOLBAR",
                          config.vr_spatial_toolbar() ? "on" : "off", error) &&
      SetEnvironmentValue("MOCKTAIL_VSYNC", config.vsync_mode(), error) &&
      SetEnvironmentValue("MOCKTAIL_ETC2_BC_TRANSCODE",
                          config.texture_compression() ? "1" : "0", error) &&
      SetEnvironmentValue("MOCKTAIL_ETC2_ENCODE_BUDGET",
                          config.smooth_texture_loading() ? "1" : "0", error) &&
      SetEnvironmentValue("MOCKTAIL_PRESENT_MODE", config.present_mode(),
                          error) &&
      SetEnvironmentValue("MOCKTAIL_PIPELINE_CACHE_MODE",
                          config.pipeline_cache_mode(), error) &&
      SetEnvironmentValue("MOCKTAIL_TEXTURE_MEMORY_MB",
                          std::to_string(config.texture_memory_mb()),
                          error) &&
      SetEnvironmentValue("MOCKTAIL_AUDIO_BUFFER_SAMPLES",
                          std::to_string(config.audio_buffer_samples()),
                          error) &&
      SetEnvironmentValue("MOCKTAIL_ASSET_OVERLAY",
                          config.asset_overlay() ? "1" : "0", error) &&
      SetEnvironmentValue("MOCKTAIL_TEXTURE_OVERRIDES",
                          config.texture_overrides() ? "1" : "0", error) &&
      SetEnvironmentValue(
          "MOCKTAIL_MULTITHREADED_RENDERING",
          config.performance().multithreaded_rendering ? "1" : "0", error) &&
      SetEnvironmentValue("MOCKTAIL_PHYSICS_WORKER_MODE",
                          std::string(PhysicsWorkerModeName(
                              config.performance().physics_worker_mode)),
                          error) &&
      SetEnvironmentValue("MOCKTAIL_MEMORY_LIMIT_MB",
                          std::to_string(config.performance().memory_limit_mb),
                          error) &&
      SetEnvironmentValue("MOCKTAIL_GAMEMODE",
                          GameModePolicyName(config.performance().game_mode),
                          error) &&
      SetEnvironmentValue("MOCKTAIL_AUDIO_OUTPUT_DEVICE",
                          config.audio_output_device(), error) &&
      SetEnvironmentValue("MOCKTAIL_AUDIO_INPUT_DEVICE",
                          config.audio_input_device(), error) &&
      SetEnvironmentValue("MOCKTAIL_USE_SYSTEM_PROXY",
                          config.use_system_proxy() ? "1" : "0", error) &&
      SetEnvironmentValue("MOCKTAIL_DISCORD_RPC_ENABLED",
                          config.discord_rpc().enabled ? "1" : "0", error) &&
      SetEnvironmentValue(
          "MOCKTAIL_DISCORD_RPC_SHOW_PLACE_NAME",
          config.discord_rpc().show_place_name ? "1" : "0", error) &&
      SetEnvironmentValue(
          "MOCKTAIL_DISCORD_RPC_SHOW_ELAPSED_TIME",
          config.discord_rpc().show_elapsed_time ? "1" : "0", error) &&
      SetEnvironmentValue("MOCKTAIL_DISCORD_RPC_JOIN_ENABLED",
                          config.discord_rpc().join_enabled ? "1" : "0",
                          error) &&
      SetEnvironmentValue(
          "MOCKTAIL_DISCORD_RPC_PUBLIC_SERVERS_ONLY",
          config.discord_rpc().public_servers_only ? "1" : "0", error) &&
      SetEnvironmentValue("MOCKTAIL_DISCORD_RPC_JOIN_BUTTON_LABEL",
                          config.discord_rpc().join_button_label, error) &&
      SetEnvironmentValue("MOCKTAIL_DISCORD_APPLICATION_ID",
                          config.discord_rpc().application_id, error) &&
      SetEnvironmentValue("MOCKTAIL_DISCORD_RPC_TEXT_BROWSING",
                          config.discord_rpc().text.browsing, error) &&
      SetEnvironmentValue("MOCKTAIL_DISCORD_RPC_TEXT_JOINING",
                          config.discord_rpc().text.joining, error) &&
      SetEnvironmentValue("MOCKTAIL_DISCORD_RPC_TEXT_PLAYING",
                          config.discord_rpc().text.playing, error) &&
      SetEnvironmentValue("MOCKTAIL_DISCORD_RPC_TEXT_STATE",
                          config.discord_rpc().text.state, error) &&
      SetEnvironmentValue("MOCKTAIL_DISCORD_RPC_TEXT_UNKNOWN_PLACE",
                          config.discord_rpc().text.unknown_place, error) &&
      SetEnvironmentValue("MOCKTAIL_DISCORD_RPC_TEXT_TITLE",
                          config.discord_rpc().text.title, error) &&
      SetEnvironmentValue("MOCKTAIL_DISCORD_RPC_IMAGE_LARGE",
                          config.discord_rpc().images.large, error) &&
      SetEnvironmentValue("MOCKTAIL_DISCORD_RPC_IMAGE_LARGE_TEXT",
                          config.discord_rpc().images.large_text, error) &&
      SetEnvironmentValue("MOCKTAIL_DISCORD_RPC_IMAGE_SMALL",
                          config.discord_rpc().images.small, error) &&
      SetEnvironmentValue("MOCKTAIL_DISCORD_RPC_IMAGE_SMALL_TEXT",
                          config.discord_rpc().images.small_text, error);
  if (!base_exported) {
    return false;
  }
  for (const auto& [name, value] : config.vr_options()) {
    if (!SetEnvironmentValue(name.c_str(), value, error)) {
      return false;
    }
  }
  if (config.mangohud() && !SetEnvironmentValue("MANGOHUD", "1", error)) {
    return false;
  }
  if (config.ca_bundle().has_value()) {
    if (!SetEnvironmentValue("MOCKTAIL_CA_BUNDLE",
                             config.ca_bundle()->string(), error)) {
      return false;
    }
  } else if (!UnsetEnvironmentValue("MOCKTAIL_CA_BUNDLE", error)) {
    return false;
  }
  if (config.roblox_http_user_agent().has_value() &&
      !SetEnvironmentValue("MOCKTAIL_USER_AGENT",
                           *config.roblox_http_user_agent(), error)) {
    return false;
  }
  if (!config.roblox_http_user_agent().has_value() &&
      !UnsetEnvironmentValue("MOCKTAIL_USER_AGENT", error)) {
    return false;
  }
  return base_exported && ExportNetworkProxyEnvironment(config, error);
}

bool ExportNetworkProxyEnvironment(const RuntimeConfig& config,
                                   std::string* error) {
  if (!config.network_proxy().has_value()) return true;
  const std::string proxy_url =
      BuildNetworkProxyUrl(*config.network_proxy(), true);
  const bool native_proxy = config.network_proxy()->scheme == "http" &&
                            config.network_proxy()->username.empty();
  return SetEnvironmentValue("MOCKTAIL_HTTP_PROXY_HOST",
                             config.network_proxy()->host, error) &&
         SetEnvironmentValue("MOCKTAIL_HTTP_PROXY_PORT",
                             std::to_string(config.network_proxy()->port),
                             error) &&
         SetEnvironmentValue("MOCKTAIL_HTTP_PROXY_SCHEME",
                             config.network_proxy()->scheme, error) &&
         SetEnvironmentValue("MOCKTAIL_HTTP_PROXY_USERNAME",
                             config.network_proxy()->username, error) &&
         SetEnvironmentValue("MOCKTAIL_HTTP_PROXY_PASSWORD",
                             config.network_proxy()->password, error) &&
         SetEnvironmentValue("http_proxy", proxy_url, error) &&
         SetEnvironmentValue("https_proxy", proxy_url, error) &&
         SetEnvironmentValue("all_proxy", proxy_url, error) &&
         SetEnvironmentValue("no_proxy", "", error) &&
         SetEnvironmentValue("NO_PROXY", "", error) &&
         SetEnvironmentValue("MOCKTAIL_NATIVE_SET_HTTP_CLIENT_PROXY",
                             native_proxy ? "1" : "0", error);
}

}  // namespace runtime
}  // namespace mocktail
