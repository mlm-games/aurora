#include "device.hpp"

#include "internal.hpp"

#include <cstdlib>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <string_view>

#include <SDL3/SDL_haptic.h>
#include <SDL3/SDL_sensor.h>
#include <SDL3/SDL_video.h>

namespace aurora::device {
namespace detail {
void shutdown_rumble() noexcept;
}

namespace {
SDL_Sensor* g_gyro = nullptr;
SDL_Sensor* g_accel = nullptr;
#if defined(SDL_PLATFORM_ANDROID)
SDL_Haptic* g_haptic = nullptr;

constexpr std::string_view kAndroidDeviceHapticName = "VIBRATOR_SERVICE";
constexpr uint32_t kIndefiniteRumbleDurationMs = 30000;

float rumble_strength(const uint16_t low, const uint16_t high) noexcept {
  const float mixed = static_cast<float>(low) * 0.6f + static_cast<float>(high) * 0.4f;
  return std::clamp(mixed / 65535.0f, 0.0f, 1.0f);
}

bool open_haptic() noexcept {
  if (g_haptic != nullptr) {
    return true;
  }

  int count = 0;
  SDL_HapticID* haptics = SDL_GetHaptics(&count);
  if (haptics == nullptr) {
    return false;
  }

  SDL_HapticID selected = 0;
  for (int i = 0; i < count; ++i) {
    const char* name = SDL_GetHapticNameForID(haptics[i]);
    if (name != nullptr && std::string_view{name} == kAndroidDeviceHapticName) {
      selected = haptics[i];
      break;
    }
  }
  SDL_free(haptics);

  if (selected == 0) {
    return false;
  }

  g_haptic = SDL_OpenHaptic(selected);
  if (g_haptic == nullptr) {
    return false;
  }
  if (!SDL_HapticRumbleSupported(g_haptic) || !SDL_InitHapticRumble(g_haptic)) {
    SDL_CloseHaptic(g_haptic);
    g_haptic = nullptr;
    return false;
  }

  return true;
}
#endif

SDL_Sensor* open_sensor(const SDL_SensorType type, SDL_Sensor*& sensor) noexcept {
  if (sensor != nullptr) {
    return sensor;
  }

  int count = 0;
  SDL_SensorID* sensors = SDL_GetSensors(&count);
  if (sensors == nullptr) {
    return nullptr;
  }

  SDL_SensorID selected = 0;
  for (int i = 0; i < count; ++i) {
    if (SDL_GetSensorTypeForID(sensors[i]) == type) {
      selected = sensors[i];
      break;
    }
  }
  SDL_free(sensors);

  if (selected == 0) {
    return nullptr;
  }

  sensor = SDL_OpenSensor(selected);
  return sensor;
}

int orientation_quarter_turns(const SDL_DisplayOrientation orientation) noexcept {
  switch (orientation) {
  case SDL_ORIENTATION_PORTRAIT:
    return 0;
  case SDL_ORIENTATION_LANDSCAPE:
    return 1;
  case SDL_ORIENTATION_PORTRAIT_FLIPPED:
    return 2;
  case SDL_ORIENTATION_LANDSCAPE_FLIPPED:
    return 3;
  default:
    return -1;
  }
}

std::atomic<int> g_host_natural_orientation{-1};
std::atomic<int> g_host_current_orientation{-1};
HostRumbleCallback g_hostRumble = nullptr;

namespace {
struct HostSensorSample {
  float data[3] = {0.0f, 0.0f, 0.0f};
  bool available = false;
};
HostSensorSample g_hostSensors[2];
std::mutex g_hostSensorMutex;

bool read_host_sensor_sample(SDL_SensorType type, float* data, const int n_values) noexcept {
  if (data == nullptr || n_values < 3) {
    return false;
  }
  if (type != SDL_SENSOR_GYRO && type != SDL_SENSOR_ACCEL) {
    return false;
  }
  const size_t index = type == SDL_SENSOR_ACCEL ? 1 : 0;
  std::lock_guard lock{g_hostSensorMutex};
  if (!g_hostSensors[index].available) {
    return false;
  }
  std::copy(g_hostSensors[index].data, g_hostSensors[index].data + 3, data);
  return true;
}

bool host_sensor_available(SDL_SensorType type) noexcept {
  if (type != SDL_SENSOR_GYRO && type != SDL_SENSOR_ACCEL) {
    return false;
  }
  std::lock_guard lock{g_hostSensorMutex};
  return g_hostSensors[type == SDL_SENSOR_ACCEL ? 1 : 0].available;
}
}  // namespace

void rotate_sensor_to_display(float* data, const int n_values) noexcept {
  if (n_values < 2) {
    return;
  }

  int natural = g_host_natural_orientation.load(std::memory_order_relaxed);
  int current = g_host_current_orientation.load(std::memory_order_relaxed);
  if (natural < 0 || current < 0) {
    const SDL_DisplayID display = SDL_GetPrimaryDisplay();
    if (display == 0) {
      return;
    }
    natural = orientation_quarter_turns(SDL_GetNaturalDisplayOrientation(display));
    current = orientation_quarter_turns(SDL_GetCurrentDisplayOrientation(display));
  }
  if (natural < 0 || current < 0) {
    return;
  }

  const float x = data[0];
  const float y = data[1];
  switch ((current - natural + 4) % 4) {
  case 1:
    data[0] = -y;
    data[1] = x;
    break;
  case 2:
    data[0] = -x;
    data[1] = -y;
    break;
  case 3:
    data[0] = y;
    data[1] = -x;
    break;
  default:
    break;
  }
}

bool read_sensor_data(const SDL_SensorType type, SDL_Sensor*& cached_sensor, float* data, const int n_values) noexcept {
  if (data == nullptr || n_values <= 0) {
    return false;
  }

  if (g_hosted) {
    // Hosted: the host owns the sensors, so SDL neither enumerates nor supplies
    // them. Falling through to the SDL path would open sensors the host never
    // uses and report data the original app's host path does not read.
    static_cast<void>(cached_sensor);
    if (!read_host_sensor_sample(type, data, n_values)) {
      return false;
    }
    rotate_sensor_to_display(data, n_values);
    return true;
  }

  SDL_Sensor* sensor = open_sensor(type, cached_sensor);
  if (sensor == nullptr) {
    return false;
  }

  SDL_UpdateSensors();
  if (!SDL_GetSensorData(sensor, data, n_values)) {
    return false;
  }
  rotate_sensor(data, n_values);
  return true;
}

void close_sensor(SDL_Sensor*& sensor) noexcept {
  if (sensor != nullptr) {
    SDL_CloseSensor(sensor);
    sensor = nullptr;
  }
}
} // namespace

void set_host_rumble(HostRumbleCallback callback) noexcept { g_hostRumble = callback; }

void set_host_sensor_sample(SDL_SensorType type, const float* data) noexcept {
  if (data == nullptr) {
    return;
  }
  if (type != SDL_SENSOR_GYRO && type != SDL_SENSOR_ACCEL) {
    return;
  }
  const size_t index = type == SDL_SENSOR_ACCEL ? 1 : 0;
  std::lock_guard lock{g_hostSensorMutex};
  std::copy(data, data + 3, g_hostSensors[index].data);
  g_hostSensors[index].available = true;
}

#if defined(SDL_PLATFORM_ANDROID)
bool rumble_available() noexcept { return open_haptic(); }

void rumble(const uint16_t low_freq_intensity, const uint16_t high_freq_intensity,
            const uint16_t duration_ms) noexcept {
  if (g_hosted && g_hostRumble != nullptr) {
    // SDL's Android haptic backend never reaches the device vibrator: it opens
    // the VIBRATOR_SERVICE pseudo device, and hapticRumble looks it up as an
    // InputDevice, which 999999 is not. The host owns the vibrator instead.
    g_hostRumble(low_freq_intensity, high_freq_intensity, duration_ms);
    return;
  }
  if (!open_haptic()) {
    return;
  }

  const float strength = rumble_strength(low_freq_intensity, high_freq_intensity);
  if (strength <= 0.0f) {
    SDL_StopHapticRumble(g_haptic);
    return;
  }

  SDL_PlayHapticRumble(g_haptic, strength,
                       duration_ms == 0 ? kIndefiniteRumbleDurationMs : static_cast<uint32_t>(duration_ms));
}

namespace detail {
void shutdown_rumble() noexcept {
  if (g_haptic != nullptr) {
    SDL_StopHapticRumble(g_haptic);
    SDL_CloseHaptic(g_haptic);
    g_haptic = nullptr;
  }
}
} // namespace detail
#elif !defined(SDL_PLATFORM_IOS) || defined(SDL_PLATFORM_TVOS)
bool rumble_available() noexcept { return false; }

void rumble(const uint16_t lowFreq, const uint16_t highFreq, const uint16_t durationMs) noexcept {
  static_cast<void>(lowFreq);
  static_cast<void>(highFreq);
  static_cast<void>(durationMs);
}

namespace detail {
void shutdown_rumble() noexcept {}
} // namespace detail
#endif

bool gyro_available() noexcept {
  if (g_hosted) {
    return host_sensor_available(SDL_SENSOR_GYRO);
  }
  return open_sensor(SDL_SENSOR_GYRO, g_gyro) != nullptr;
}

bool gyro(float* data, const int n_values) noexcept {
  return read_sensor_data(SDL_SENSOR_GYRO, g_gyro, data, n_values);
}

bool accel_available() noexcept {
  if (g_hosted) {
    return host_sensor_available(SDL_SENSOR_ACCEL);
  }
  return open_sensor(SDL_SENSOR_ACCEL, g_accel) != nullptr;
}

bool accel(float* data, const int n_values) noexcept {
  return read_sensor_data(SDL_SENSOR_ACCEL, g_accel, data, n_values);
}

SDL_Sensor* sensor(SDL_SensorType type) noexcept {
  if (type == SDL_SENSOR_ACCEL) {
    return open_sensor(type, g_accel);
  }

  if (type == SDL_SENSOR_GYRO) {
    return open_sensor(type, g_gyro);
  }

  return nullptr;
}

void set_sensor_orientation(const int natural_quarter_turns, const int current_quarter_turns) noexcept {
  g_host_natural_orientation.store(natural_quarter_turns, std::memory_order_relaxed);
  g_host_current_orientation.store(current_quarter_turns, std::memory_order_relaxed);
}

void rotate_sensor(float* data, int count) noexcept {
  if (count < 2) {
    return;
  }

  int natural = g_host_natural_orientation;
  int current = g_host_current_orientation;
  if (natural < 0 || current < 0) {
    const SDL_DisplayID display = SDL_GetPrimaryDisplay();
    if (display == 0) {
      return;
    }
    natural = orientation_quarter_turns(SDL_GetNaturalDisplayOrientation(display));
    current = orientation_quarter_turns(SDL_GetCurrentDisplayOrientation(display));
  }
  if (natural < 0 || current < 0) {
    return;
  }

  const float x = data[0];
  const float y = data[1];
  switch ((current - natural + 4) % 4) {
  case 1:
    data[0] = -y;
    data[1] = x;
    break;
  case 2:
    data[0] = -x;
    data[1] = -y;
    break;
  case 3:
    data[0] = y;
    data[1] = -x;
    break;
  default:
    break;
  }
}

void shutdown() noexcept {
  detail::shutdown_rumble();
  close_sensor(g_gyro);
  close_sensor(g_accel);
}
} // namespace aurora::device
