#pragma once

#include <SDL3/SDL_sensor.h>

#include <cstdint>

#include <SDL3/SDL_sensor.h>

namespace aurora::device {

bool rumble_available() noexcept;
void rumble(uint16_t lowFreq, uint16_t highFreq, uint16_t durationMs) noexcept;

bool gyro_available() noexcept;
bool gyro(float* data, int n_values) noexcept;

bool accel_available() noexcept;
bool accel(float* data, int n_values) noexcept;

SDL_Sensor* sensor(SDL_SensorType type) noexcept;
void rotate_sensor(float* data, int count) noexcept;
void set_sensor_orientation(int natural_quarter_turns, int current_quarter_turns) noexcept;

using HostRumbleCallback = void (*)(uint16_t lowFreq, uint16_t highFreq, uint16_t durationMs);
void set_host_rumble(HostRumbleCallback callback) noexcept;
void set_host_sensor_sample(SDL_SensorType type, const float* data) noexcept;
void shutdown() noexcept;

} // namespace aurora::device
