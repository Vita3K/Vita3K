// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

#include <motion/event_handler.h>
#include <motion/functions.h>
#include <motion/state.h>

#include <config/state.h>
#include <ctrl/state.h>

#include <util/log.h>

#include <SDL3/SDL_gamepad.h>
#include <numbers>

void set_display_rotation(MotionState &state, int rotation) {
    state.device_native_rotation = static_cast<DeviceRotation>(rotation);
}

static void detect_device_motion_support(MotionState &state) {
    state.device_accel_id = 0;
    state.device_gyro_id = 0;

    int num_sensors;
    auto sensors_id = SDL_GetSensors(&num_sensors);
    if (!sensors_id || (num_sensors <= 0)) {
        state.has_device_motion_support = false;
        return;
    }

    for (int idx = 0; idx < num_sensors; idx++) {
        switch (SDL_GetSensorTypeForID(sensors_id[idx])) {
        case SDL_SENSOR_ACCEL:
            state.device_accel_id = sensors_id[idx];
            break;
        case SDL_SENSOR_GYRO:
            state.device_gyro_id = sensors_id[idx];
            break;
        default:
            break;
        }

        if ((state.device_accel_id != 0) && (state.device_gyro_id != 0))
            break;
    }

    SDL_free(sensors_id);

    state.has_device_motion_support = ((state.device_accel_id != 0) && (state.device_gyro_id != 0));
}

static std::string device_rotation_to_string(DeviceRotation rotation) {
    switch (rotation) {
    case ROTATION_0:
        return "ROTATION_0";
    case ROTATION_90:
        return "ROTATION_90";
    case ROTATION_180:
        return "ROTATION_180";
    case ROTATION_270:
        return "ROTATION_270";
    default:
        return "UNKNOWN_ROTATION";
    }
}

void MotionState::init() {
    reset_runtime();
    has_device_motion_support = false;
    device_accel_id = 0;
    device_gyro_id = 0;
}

void MotionState::clear_device_motion_support() {
    stop_sensor_sampling();
    has_device_motion_support = false;
    device_accel_id = 0;
    device_gyro_id = 0;
}

void MotionState::refresh_device_motion_support() {
    clear_device_motion_support();
    detect_device_motion_support(*this);

    if (has_device_motion_support)
        LOG_INFO("Device has a built-in accelerometer and gyroscope (native display rotation: {}).", device_rotation_to_string(device_native_rotation));
}

void MotionState::stop_sensor_sampling() {
    {
        const std::lock_guard<std::mutex> guard(mutex);
        is_sampling = false;
        trigger_tilt.reset();
    }
    device_accel.reset();
    device_gyro.reset();
}

void MotionState::start_sensor_sampling() {
    const auto open_sensor = [](SDL_SensorPtr &sensor, uint32_t sensor_id, const char *name) {
        if (sensor_id == 0) {
            LOG_ERROR("No {} sensor ID available to open.", name);
            return false;
        }

        SDL_Sensor *raw_sensor = SDL_OpenSensor(sensor_id);
        if (!raw_sensor) {
            LOG_ERROR("Failed to open {} sensor with ID {}: {}", name, sensor_id, SDL_GetError());
            return false;
        }

        sensor.reset(raw_sensor);
        return true;
    };

    if (has_device_motion_support
        && (!open_sensor(device_accel, device_accel_id, "accelerometer") || !open_sensor(device_gyro, device_gyro_id, "gyroscope"))) {
        clear_device_motion_support();
    }
    // Sampling can continue with a controller or synthetic tilt even without device sensors.
    is_sampling = true;
}

void MotionState::reset_runtime() {
    stop_sensor_sampling();
    trigger_tilt_yaw = 0.0f;
    motion_data.ResetQuaternion();
    motion_data.ResetRotations();
    last_counter = 0;
    last_gyro_timestamp = 0;
    last_accel_timestamp = 0;
    last_updated_gyro_timestamp = 0;
    last_updated_accel_timestamp = 0;
}

SceFVector3 get_acceleration(const MotionState &state) {
    const auto &input = state.trigger_tilt ? state.trigger_tilt->motion_data : state.motion_data;
    const Util::Vec3f accelerometer = input.GetAcceleration();
    return {
        accelerometer.x,
        accelerometer.y,
        accelerometer.z,
    };
}

SceFVector3 get_gyroscope(const MotionState &state) {
    const Util::Vec3f gyroscope = state.trigger_tilt
        ? state.trigger_tilt->angular_velocity
        : state.motion_data.GetGyroscope() * 2.f * std::numbers::pi_v<float>;
    return {
        gyroscope.x,
        gyroscope.y,
        gyroscope.z,
    };
}

Util::Quaternion<SceFloat> get_orientation(const MotionState &state) {
    if (state.trigger_tilt) {
        const auto &tilt = *state.trigger_tilt;
        // The trigger model uses -Z gravity; the guest quaternion uses -Y gravity.
        const auto guest_frame = Util::MakeQuaternion({ 1.0f, 0.0f, 0.0f }, -std::numbers::pi_v<float> / 2.0f);
        const auto yaw = Util::MakeQuaternion({ 0.0f, 1.0f, 0.0f }, state.trigger_tilt_yaw);
        return yaw * guest_frame * tilt.pose;
    }
    auto quat = state.motion_data.GetOrientation();
    return {
        { -quat.xyz[1], -quat.w, quat.xyz[0] },
        -quat.xyz[2],
    };
}

SceBool get_gyro_bias_correction(const MotionState &state) {
    return state.motion_data.IsGyroBiasEnabled();
}

void set_gyro_bias_correction(MotionState &state, SceBool setValue) {
    state.motion_data.EnableGyroBias(setValue);
}

SceBool get_tilt_correction(MotionState &state) {
    return state.motion_data.IsTiltCorrectionEnabled();
}

void set_tilt_correction(MotionState &state, SceBool setValue) {
    state.motion_data.EnableTiltCorrection(setValue);
}

SceBool get_deadband(MotionState &state) {
    return state.motion_data.IsDeadbandEnabled();
}

void set_deadband(MotionState &state, SceBool setValue) {
    state.motion_data.EnableDeadband(setValue);
}

SceFloat get_angle_threshold(const MotionState &state) {
    return state.motion_data.GetAngleThreshold();
}

void set_angle_threshold(MotionState &state, SceFloat setValue) {
    const std::lock_guard<std::mutex> guard(state.mutex);
    state.motion_data.SetAngleThreshold(setValue);
}

SceFVector3 get_basic_orientation(const MotionState &state) {
    const auto &input = state.trigger_tilt ? state.trigger_tilt->motion_data : state.motion_data;
    return input.GetBasicOrientation();
}

uint64_t get_motion_timestamp(const MotionState &state) {
    return state.trigger_tilt ? state.trigger_tilt->timestamp : state.last_accel_timestamp;
}

constexpr uint64_t to_microseconds(uint64_t ns) {
    return ns / 1000;
}

template <typename SensorEvent>
static void handle_motion_event(EmuEnvState &emuenv, int32_t sensor_type, const SensorEvent &sensor) {
    if (!emuenv.motion.is_sampling)
        return;

    if (!emuenv.ctrl.has_motion_support && !emuenv.motion.has_device_motion_support)
        return;

    const auto from_gamepad = sensor.type == SDL_EVENT_GAMEPAD_SENSOR_UPDATE;
    const auto get_processed_sensor_data = [&]() {
        Util::Vec3f data = { sensor.data[0], sensor.data[1], sensor.data[2] };
        if (!from_gamepad) {
            switch (emuenv.motion.device_native_rotation) {
            case ROTATION_90: // portrait -> landscape left
                std::tie(data.x, data.y, data.z) = std::make_tuple(-data.y, data.x, data.z);
                break;
            case ROTATION_180: // upside-down
                data.x *= -1.f;
                data.y *= -1.f;
                break;
            case ROTATION_270: // portrait -> landscape right
                std::tie(data.x, data.y, data.z) = std::make_tuple(data.y, -data.x, data.z);
                break;
            default: // ROTATION_0 or unknown: no transform
                break;
            }
        } else {
            std::tie(data.x, data.y, data.z) = std::make_tuple(data.x, -data.z, data.y);
            if (emuenv.cfg.invert_motion != emuenv.motion.gamepad_motion_inverted) {
                // keep the learned gyro bias in the same frame as the samples, or a still controller drifts
                emuenv.motion.gamepad_motion_inverted = emuenv.cfg.invert_motion;
                emuenv.motion.motion_data.FlipGamepadGyroBiasXY();
            }
            if (emuenv.cfg.invert_motion) { // gamepad held upside down
                data.x *= -1.f;
                data.y *= -1.f;
            }
        }

        return data;
    };

    const uint64_t sensor_timestamp = (sensor.sensor_timestamp > 0)
        ? to_microseconds(sensor.sensor_timestamp) // convert ns -> us
        : std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();

    auto sensor_data = get_processed_sensor_data();

    const std::lock_guard<std::mutex> guard(emuenv.motion.mutex);
    if (!emuenv.motion.is_sampling)
        return;

    if (sensor_type == SDL_SENSOR_ACCEL) {
        sensor_data /= -SDL_STANDARD_GRAVITY;
        emuenv.motion.motion_data.SetAcceleration(sensor_data);
        emuenv.motion.last_updated_accel_timestamp = sensor_timestamp;
    } else if (sensor_type == SDL_SENSOR_GYRO) {
        sensor_data /= 2.f * std::numbers::pi_v<float>;
        emuenv.motion.motion_data.SetGyroscope(sensor_data, from_gamepad);
        emuenv.motion.last_updated_gyro_timestamp = sensor_timestamp;
    }
}

void handle_motion_event(EmuEnvState &emuenv, int32_t sensor_type, const SDL_SensorEvent &sensor) {
    handle_motion_event<SDL_SensorEvent>(emuenv, sensor_type, sensor);
}

void handle_motion_event(EmuEnvState &emuenv, int32_t sensor_type, const SDL_GamepadSensorEvent &sensor) {
    handle_motion_event<SDL_GamepadSensorEvent>(emuenv, sensor_type, sensor);
}

static void refresh_trigger_tilt(TriggerTiltState &tilt, float acceleration_x, float angle_threshold) {
    using namespace std::chrono;
    const uint64_t now = duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
    const float dt = tilt.timestamp
        ? std::min(static_cast<float>(now - tilt.timestamp) / 1'000'000.0f, 0.1f)
        : 1.0f / 60.0f;
    tilt.timestamp = now;

    // Scale the gravity component rather than the angle, so full pressure at 10% gives 0.1 g.
    const float target = std::asin(std::clamp(acceleration_x, -1.0f, 1.0f));
    constexpr float response = 24.0f;
    const float error = tilt.angle - target;
    const float slope = tilt.angle_rate + error * response;
    const float decay = std::exp(-response * dt);
    tilt.angle = target + (error + slope * dt) * decay;
    tilt.angle_rate = (tilt.angle_rate - slope * response * dt) * decay;

    const auto neutral_pitch = Util::MakeQuaternion({ 1.0f, 0.0f, 0.0f }, std::numbers::pi_v<float> / 4.0f);
    tilt.pose = Util::MakeQuaternion({ 0.0f, 1.0f, 0.0f }, tilt.angle) * neutral_pitch;
    tilt.angular_velocity = Util::QuaternionRotate(neutral_pitch.Inverse(), Util::Vec3f{ 0.0f, tilt.angle_rate, 0.0f });
    tilt.motion_data.SetAcceleration(Util::QuaternionRotate(tilt.pose.Inverse(), Util::Vec3f{ 0.0f, 0.0f, -1.0f }));
    tilt.motion_data.SetAngleThreshold(angle_threshold);
    tilt.motion_data.UpdateBasicOrientation();
}

void refresh_motion(MotionState &state, const CtrlState &ctrl_state, std::optional<float> trigger_acceleration) {
    const std::lock_guard<std::mutex> guard(state.mutex);
    if (!state.is_sampling)
        return;

    if (trigger_acceleration) {
        if (!state.trigger_tilt)
            state.trigger_tilt.emplace();
        refresh_trigger_tilt(*state.trigger_tilt, *trigger_acceleration, state.motion_data.GetAngleThreshold());
    } else {
        state.trigger_tilt.reset();
    }

    const bool has_sensors = ctrl_state.has_motion_support || state.has_device_motion_support;
    if (has_sensors) {
        state.motion_data.UpdateOrientation(state.last_updated_accel_timestamp - state.last_accel_timestamp);
        state.motion_data.UpdateBasicOrientation();
        state.motion_data.UpdateRotation(state.last_updated_gyro_timestamp - state.last_gyro_timestamp);
        state.last_accel_timestamp = state.last_updated_accel_timestamp;
        state.last_gyro_timestamp = state.last_updated_gyro_timestamp;
    }
    if (has_sensors || state.trigger_tilt)
        ++state.last_counter;
}
