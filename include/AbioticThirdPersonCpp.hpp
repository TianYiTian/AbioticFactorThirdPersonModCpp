#pragma once

#include <atomic>
#include <string>

#include <NativeDetours.hpp>
#include <Mod/CppUserModBase.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/Rotator.hpp>
#include <Unreal/UnrealCoreStructs.hpp>

namespace RC::AbioticThirdPersonCpp
{
    struct ArmLengthSnapshot
    {
        bool has_saved_value{false};
        float target_arm_length{0.0f};
    };

    struct CameraOffsetSnapshot
    {
        ArmLengthSnapshot spring_arm{};
        ArmLengthSnapshot emote_spring_arm{};
        bool has_camera_relative_location{false};
        RC::Unreal::FVector camera_relative_location{};
    };

    class AbioticThirdPersonCpp : public CppUserModBase
    {
      public:
        AbioticThirdPersonCpp();

        auto on_unreal_init() -> void override;
        auto on_update() -> void override;

      private:
        bool m_third_person_enabled{false};
        bool m_camera_relative_movement_enabled{false};
        float m_camera_target_arm_length{100.0f};
        double m_camera_relative_x{0.0};
        double m_camera_relative_y{30.0};
        double m_camera_relative_z{40.0};
        double m_fixed_yaw_offset{0.0};
        std::atomic<unsigned> m_pending_camera_toggle_count{0};
        std::atomic<int> m_pending_target_arm_length_steps{0};
        std::atomic<int> m_pending_camera_y_steps{0};
        std::atomic<int> m_pending_camera_z_steps{0};
        std::atomic<unsigned> m_pending_camera_preset_reset_count{0};
        std::atomic<unsigned> m_pending_target_arm_length_reset_count{0};
        std::atomic<unsigned> m_pending_camera_y_reset_count{0};
        std::atomic<unsigned> m_pending_camera_z_reset_count{0};
        std::atomic<int> m_pending_fixed_yaw_offset_steps{0};
        std::atomic<unsigned> m_pending_fixed_yaw_offset_reset_count{0};
        NativeDetours m_native_detours{};
        CameraOffsetSnapshot m_camera_offset_snapshot{};

      private:
        auto register_hotkeys() -> void;
        auto request_toggle() -> void;
        auto request_target_arm_length_adjust(int steps) -> void;
        auto request_camera_y_adjust(int steps) -> void;
        auto request_camera_z_adjust(int steps) -> void;
        auto request_camera_preset_reset() -> void;
        auto request_target_arm_length_reset() -> void;
        auto request_camera_y_reset() -> void;
        auto request_camera_z_reset() -> void;
        auto request_fixed_yaw_offset_adjust(int steps) -> void;
        auto request_fixed_yaw_offset_reset() -> void;
        auto load_camera_config() -> void;
        auto save_camera_config(const std::wstring& action_label) const -> void;
        auto process_game_thread_work() -> void;
        auto has_pending_game_thread_work() const -> bool;
        auto on_toggle_requested() -> void;
        auto on_target_arm_length_adjust_requested(int steps) -> void;
        auto on_camera_y_adjust_requested(int steps) -> void;
        auto on_camera_z_adjust_requested(int steps) -> void;
        auto on_camera_preset_reset_requested() -> void;
        auto on_target_arm_length_reset_requested() -> void;
        auto on_camera_y_reset_requested() -> void;
        auto on_camera_z_reset_requested() -> void;
        auto on_fixed_yaw_offset_adjust_requested(int steps) -> void;
        auto on_fixed_yaw_offset_reset_requested() -> void;
        auto apply_current_facing_offset_preset() -> void;
        auto apply_fixed_yaw_offset(const std::wstring& action_label) -> void;
        auto reapply_camera_preset_if_needed(const std::wstring& action_label) -> void;
        auto format_camera_preset_state() const -> std::wstring;
        auto format_facing_preset_state() const -> std::wstring;
    };
} // namespace RC::AbioticThirdPersonCpp
