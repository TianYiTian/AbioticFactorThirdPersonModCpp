#include <AbioticThirdPersonCpp.hpp>

#include <cstdint>
#include <format>
#include <string>

#include <DynamicOutput/Output.hpp>
#include <Input/Handler.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/FProperty.hpp>
#include <Unreal/Hooks.hpp>
#include <Unreal/UObject.hpp>
#include <Unreal/UObjectGlobals.hpp>
#include <Unreal/UFunction.hpp>

namespace
{
    using namespace RC::Unreal;

    struct SwitchCameraViewParams
    {
        bool TP_Camera{};
    };

    struct BoolFunctionParams
    {
        bool Value{};
    };

    struct PlayerContext
    {
        UObject* player_controller{};
        AActor* pawn{};
    };

    constexpr float kBaselineTargetArmLength = 100.0f;
    constexpr double kBaselineCameraRelativeX = 0.0;
    constexpr double kBaselineCameraRelativeY = 30.0;
    constexpr double kBaselineCameraRelativeZ = 40.0;
    constexpr float kMinTargetArmLength = 50.0f;
    constexpr float kTargetArmLengthStep = 10.0f;
    constexpr double kCameraYStep = 5.0;
    constexpr double kCameraZStep = 5.0;
    constexpr double kFixedYawOffsetStep = 5.0;

    auto copy_vector(FVector& destination, const FVector& source) -> void
    {
        destination.SetX(source.X());
        destination.SetY(source.Y());
        destination.SetZ(source.Z());
    }

    auto find_player_context() -> PlayerContext
    {
        PlayerContext context{};
        context.player_controller = UObjectGlobals::FindFirstOf(STR("Abiotic_PlayerController_C"));
        if (!context.player_controller)
        {
            return context;
        }

        auto* pawn_ptr = context.player_controller->GetValuePtrByPropertyNameInChain<UObject*>(STR("Pawn"));
        if (pawn_ptr && *pawn_ptr)
        {
            context.pawn = static_cast<AActor*>(*pawn_ptr);
        }

        return context;
    }

    auto get_object_property(UObject* object, const wchar_t* property_name) -> UObject*
    {
        if (!object)
        {
            return nullptr;
        }

        auto* value = object->GetValuePtrByPropertyNameInChain<UObject*>(property_name);
        return value ? *value : nullptr;
    }

    auto write_target_arm_length(UObject* spring_arm, float value) -> bool
    {
        if (!spring_arm)
        {
            return false;
        }

        if (auto* target_arm_length = spring_arm->GetValuePtrByPropertyNameInChain<float>(STR("TargetArmLength")))
        {
            *target_arm_length = value;
            return true;
        }

        return false;
    }

    auto write_relative_location(UObject* object, double x, double y, double z) -> bool
    {
        if (!object)
        {
            return false;
        }

        if (auto* relative_location = object->GetValuePtrByPropertyNameInChain<FVector>(STR("RelativeLocation")))
        {
            relative_location->SetX(x);
            relative_location->SetY(y);
            relative_location->SetZ(z);
            return true;
        }

        return false;
    }

    auto call_switch_camera_view(AActor* pawn, bool enable_third_person) -> bool
    {
        if (!pawn)
        {
            return false;
        }

        auto* function = pawn->GetFunctionByNameInChain(STR("SwitchCameraView"));
        if (!function)
        {
            return false;
        }

        SwitchCameraViewParams params{enable_third_person};
        pawn->ProcessEvent(function, &params);
        return true;
    }

    auto refresh_visibility_helpers(AActor* pawn, bool enable_third_person) -> void
    {
        if (!pawn)
        {
            return;
        }

        if (auto* function = pawn->GetFunctionByNameInChain(STR("Evaluate TP Item Visibility")))
        {
            BoolFunctionParams params{enable_third_person};
            pawn->ProcessEvent(function, &params);
        }

        if (auto* function = pawn->GetFunctionByNameInChain(STR("EvaluateEmoteVisibility")))
        {
            pawn->ProcessEvent(function, nullptr);
        }
    }

    auto save_arm_length(UObject* spring_arm, RC::AbioticThirdPersonCpp::ArmLengthSnapshot& snapshot) -> void
    {
        if (!spring_arm || snapshot.has_saved_value)
        {
            return;
        }

        if (auto* target_arm_length = spring_arm->GetValuePtrByPropertyNameInChain<float>(STR("TargetArmLength")))
        {
            snapshot.target_arm_length = *target_arm_length;
            snapshot.has_saved_value = true;
        }
    }

    auto restore_arm_length(UObject* spring_arm, const RC::AbioticThirdPersonCpp::ArmLengthSnapshot& snapshot) -> void
    {
        if (spring_arm && snapshot.has_saved_value)
        {
            write_target_arm_length(spring_arm, snapshot.target_arm_length);
        }
    }

    auto save_camera_snapshot(
        UObject* spring_arm,
        UObject* emote_spring_arm,
        UObject* third_person_camera,
        RC::AbioticThirdPersonCpp::CameraOffsetSnapshot& snapshot) -> void
    {
        save_arm_length(spring_arm, snapshot.spring_arm);
        save_arm_length(emote_spring_arm, snapshot.emote_spring_arm);

        if (third_person_camera && !snapshot.has_camera_relative_location)
        {
            if (auto* relative_location = third_person_camera->GetValuePtrByPropertyNameInChain<FVector>(STR("RelativeLocation")))
            {
                copy_vector(snapshot.camera_relative_location, *relative_location);
                snapshot.has_camera_relative_location = true;
            }
        }
    }

    auto apply_third_person_camera_preset(
        AActor* pawn,
        RC::AbioticThirdPersonCpp::CameraOffsetSnapshot& snapshot,
        float target_arm_length,
        double camera_relative_x,
        double camera_relative_y,
        double camera_relative_z) -> void
    {
        auto* spring_arm = get_object_property(pawn, STR("SpringArm"));
        auto* emote_spring_arm = get_object_property(pawn, STR("EmoteSpringArm"));
        auto* third_person_camera = get_object_property(pawn, STR("ThirdPersonCamera"));

        save_camera_snapshot(spring_arm, emote_spring_arm, third_person_camera, snapshot);

        const auto wrote_spring_arm = write_target_arm_length(spring_arm, target_arm_length);
        const auto wrote_emote_spring_arm = write_target_arm_length(emote_spring_arm, target_arm_length);
        const auto wrote_camera = write_relative_location(
            third_person_camera,
            camera_relative_x,
            camera_relative_y,
            camera_relative_z);

        Output::send<LogLevel::Warning>(
            STR("[AbioticThirdPersonCpp] Applied camera preset arm={} cameraRel=(X={:.2f}, Y={:.2f}, Z={:.2f}) wroteSpring={} wroteEmote={} wroteCamera={}\n"),
            target_arm_length,
            camera_relative_x,
            camera_relative_y,
            camera_relative_z,
            wrote_spring_arm ? STR("true") : STR("false"),
            wrote_emote_spring_arm ? STR("true") : STR("false"),
            wrote_camera ? STR("true") : STR("false"));
    }

    auto restore_camera_preset(AActor* pawn, const RC::AbioticThirdPersonCpp::CameraOffsetSnapshot& snapshot) -> void
    {
        auto* spring_arm = get_object_property(pawn, STR("SpringArm"));
        auto* emote_spring_arm = get_object_property(pawn, STR("EmoteSpringArm"));
        auto* third_person_camera = get_object_property(pawn, STR("ThirdPersonCamera"));

        restore_arm_length(spring_arm, snapshot.spring_arm);
        restore_arm_length(emote_spring_arm, snapshot.emote_spring_arm);

        if (third_person_camera && snapshot.has_camera_relative_location)
        {
            if (auto* relative_location = third_person_camera->GetValuePtrByPropertyNameInChain<FVector>(STR("RelativeLocation")))
            {
                copy_vector(*relative_location, snapshot.camera_relative_location);
            }
        }

        Output::send<LogLevel::Warning>(
            STR("[AbioticThirdPersonCpp] Restored camera preset springArmSaved={} emoteSaved={} cameraLocationSaved={}\n"),
            snapshot.spring_arm.has_saved_value ? STR("true") : STR("false"),
            snapshot.emote_spring_arm.has_saved_value ? STR("true") : STR("false"),
            snapshot.has_camera_relative_location ? STR("true") : STR("false"));
    }
}

namespace RC::AbioticThirdPersonCpp
{
    using namespace RC::Input;
    using namespace RC::Unreal;

    AbioticThirdPersonCpp::AbioticThirdPersonCpp()
    {
        ModName = STR("AbioticThirdPersonCpp");
        ModVersion = STR("0.10.2");
        ModAuthors = STR("OpenAI");
        ModDescription = STR("UE4SS C++ third-person camera toggle with fixed yaw facing offset and movement compensation for Abiotic Factor.");
        m_native_detours.set_third_person_enabled(false);
        m_native_detours.set_camera_relative_movement_enabled(false);
        m_native_detours.set_movement_rewrite_yaw_offset(0.0);
        apply_current_facing_offset_preset();
    }

    auto AbioticThirdPersonCpp::on_unreal_init() -> void
    {
        Output::send<LogLevel::Warning>(
            STR("[AbioticThirdPersonCpp] Unreal initialized. Release path: camera=100 rel=(0,30,40), F9 camera toggle with auto-decouple, Ctrl/Alt+F5 fixed yaw, Ctrl/Alt+F6/F7/F8 camera tuning, Ctrl+Alt+F9 full reset.\n"));
        register_hotkeys();

        Hook::RegisterEngineTickPostCallback([this](UEngine*, float) {
            process_game_thread_work();
        });

        Output::send<LogLevel::Warning>(STR("[AbioticThirdPersonCpp] Registered EngineTick game-thread worker.\n"));
    }

    auto AbioticThirdPersonCpp::on_update() -> void
    {
        // UE object calls are unsafe here; EngineTick handles game-thread work.
    }

    auto AbioticThirdPersonCpp::process_game_thread_work() -> void
    {
        const auto camera_toggle_count = m_pending_camera_toggle_count.exchange(0);
        for (auto index = 0U; index < camera_toggle_count; ++index)
        {
            on_toggle_requested();
        }

        const auto camera_preset_reset_count = m_pending_camera_preset_reset_count.exchange(0);
        for (auto index = 0U; index < camera_preset_reset_count; ++index)
        {
            on_camera_preset_reset_requested();
        }

        const auto fixed_yaw_offset_reset_count = m_pending_fixed_yaw_offset_reset_count.exchange(0);
        for (auto index = 0U; index < fixed_yaw_offset_reset_count; ++index)
        {
            on_fixed_yaw_offset_reset_requested();
        }

        const auto target_arm_length_reset_count = m_pending_target_arm_length_reset_count.exchange(0);
        for (auto index = 0U; index < target_arm_length_reset_count; ++index)
        {
            on_target_arm_length_reset_requested();
        }

        const auto camera_y_reset_count = m_pending_camera_y_reset_count.exchange(0);
        for (auto index = 0U; index < camera_y_reset_count; ++index)
        {
            on_camera_y_reset_requested();
        }

        const auto camera_z_reset_count = m_pending_camera_z_reset_count.exchange(0);
        for (auto index = 0U; index < camera_z_reset_count; ++index)
        {
            on_camera_z_reset_requested();
        }

        const auto target_arm_length_steps = m_pending_target_arm_length_steps.exchange(0);
        if (target_arm_length_steps != 0)
        {
            on_target_arm_length_adjust_requested(target_arm_length_steps);
        }

        const auto camera_y_steps = m_pending_camera_y_steps.exchange(0);
        if (camera_y_steps != 0)
        {
            on_camera_y_adjust_requested(camera_y_steps);
        }

        const auto camera_z_steps = m_pending_camera_z_steps.exchange(0);
        if (camera_z_steps != 0)
        {
            on_camera_z_adjust_requested(camera_z_steps);
        }

        const auto fixed_yaw_offset_steps = m_pending_fixed_yaw_offset_steps.exchange(0);
        if (fixed_yaw_offset_steps != 0)
        {
            on_fixed_yaw_offset_adjust_requested(fixed_yaw_offset_steps);
        }
    }

    auto AbioticThirdPersonCpp::has_pending_game_thread_work() const -> bool
    {
        return m_pending_camera_toggle_count.load() > 0 ||
               m_pending_target_arm_length_steps.load() != 0 ||
               m_pending_camera_y_steps.load() != 0 ||
               m_pending_camera_z_steps.load() != 0 ||
               m_pending_camera_preset_reset_count.load() > 0 ||
               m_pending_target_arm_length_reset_count.load() > 0 ||
               m_pending_camera_y_reset_count.load() > 0 ||
               m_pending_camera_z_reset_count.load() > 0 ||
               m_pending_fixed_yaw_offset_steps.load() != 0 ||
               m_pending_fixed_yaw_offset_reset_count.load() > 0;
    }

    auto AbioticThirdPersonCpp::register_hotkeys() -> void
    {
        register_keydown_event(Key::F9, [this]() {
            request_toggle();
        });

        register_keydown_event(Key::F9, Handler::ModifierKeyArray{ModifierKey::CONTROL, ModifierKey::ALT}, [this]() {
            request_camera_preset_reset();
        });

        register_keydown_event(Key::F6, Handler::ModifierKeyArray{ModifierKey::CONTROL}, [this]() {
            request_target_arm_length_adjust(1);
        });

        register_keydown_event(Key::F6, Handler::ModifierKeyArray{ModifierKey::ALT}, [this]() {
            request_target_arm_length_adjust(-1);
        });

        register_keydown_event(Key::F6, Handler::ModifierKeyArray{ModifierKey::CONTROL, ModifierKey::ALT}, [this]() {
            request_target_arm_length_reset();
        });

        register_keydown_event(Key::F7, Handler::ModifierKeyArray{ModifierKey::CONTROL}, [this]() {
            request_camera_y_adjust(1);
        });

        register_keydown_event(Key::F7, Handler::ModifierKeyArray{ModifierKey::ALT}, [this]() {
            request_camera_y_adjust(-1);
        });

        register_keydown_event(Key::F7, Handler::ModifierKeyArray{ModifierKey::CONTROL, ModifierKey::ALT}, [this]() {
            request_camera_y_reset();
        });

        register_keydown_event(Key::F8, Handler::ModifierKeyArray{ModifierKey::CONTROL}, [this]() {
            request_camera_z_adjust(1);
        });

        register_keydown_event(Key::F8, Handler::ModifierKeyArray{ModifierKey::ALT}, [this]() {
            request_camera_z_adjust(-1);
        });

        register_keydown_event(Key::F8, Handler::ModifierKeyArray{ModifierKey::CONTROL, ModifierKey::ALT}, [this]() {
            request_camera_z_reset();
        });

        register_keydown_event(Key::F5, Handler::ModifierKeyArray{ModifierKey::CONTROL}, [this]() {
            request_fixed_yaw_offset_adjust(1);
        });

        register_keydown_event(Key::F5, Handler::ModifierKeyArray{ModifierKey::ALT}, [this]() {
            request_fixed_yaw_offset_adjust(-1);
        });

        register_keydown_event(Key::F5, Handler::ModifierKeyArray{ModifierKey::CONTROL, ModifierKey::ALT}, [this]() {
            request_fixed_yaw_offset_reset();
        });

        Output::send<LogLevel::Warning>(
            STR("[AbioticThirdPersonCpp] Registered F9 toggle, Ctrl+Alt+F9 full reset, Ctrl/Alt+F6 arm, Ctrl/Alt+F7 side, Ctrl/Alt+F8 height, Ctrl/Alt+F5 fixed yaw, Ctrl+Alt+F5/F6/F7/F8 resets.\n"));
    }

    auto AbioticThirdPersonCpp::request_toggle() -> void
    {
        m_pending_camera_toggle_count.fetch_add(1);
        Output::send<LogLevel::Warning>(STR("[AbioticThirdPersonCpp] F9 queued for game thread.\n"));
    }

    auto AbioticThirdPersonCpp::request_target_arm_length_adjust(int steps) -> void
    {
        m_pending_target_arm_length_steps.fetch_add(steps);
        Output::send<LogLevel::Warning>(
            STR("[AbioticThirdPersonCpp] {}+F6 TargetArmLength adjust queued for game thread.\n"),
            steps >= 0 ? STR("Ctrl") : STR("Alt"));
    }

    auto AbioticThirdPersonCpp::request_camera_y_adjust(int steps) -> void
    {
        m_pending_camera_y_steps.fetch_add(steps);
        Output::send<LogLevel::Warning>(
            STR("[AbioticThirdPersonCpp] {}+F7 camera Y adjust queued for game thread.\n"),
            steps >= 0 ? STR("Ctrl") : STR("Alt"));
    }

    auto AbioticThirdPersonCpp::request_camera_z_adjust(int steps) -> void
    {
        m_pending_camera_z_steps.fetch_add(steps);
        Output::send<LogLevel::Warning>(
            STR("[AbioticThirdPersonCpp] {}+F8 camera Z adjust queued for game thread.\n"),
            steps >= 0 ? STR("Ctrl") : STR("Alt"));
    }

    auto AbioticThirdPersonCpp::request_camera_preset_reset() -> void
    {
        m_pending_camera_preset_reset_count.fetch_add(1);
        Output::send<LogLevel::Warning>(
            STR("[AbioticThirdPersonCpp] Ctrl+Alt+F9 full preset reset queued for game thread.\n"));
    }

    auto AbioticThirdPersonCpp::request_target_arm_length_reset() -> void
    {
        m_pending_target_arm_length_reset_count.fetch_add(1);
        Output::send<LogLevel::Warning>(
            STR("[AbioticThirdPersonCpp] Ctrl+Alt+F6 TargetArmLength reset queued for game thread.\n"));
    }

    auto AbioticThirdPersonCpp::request_camera_y_reset() -> void
    {
        m_pending_camera_y_reset_count.fetch_add(1);
        Output::send<LogLevel::Warning>(
            STR("[AbioticThirdPersonCpp] Ctrl+Alt+F7 camera Y reset queued for game thread.\n"));
    }

    auto AbioticThirdPersonCpp::request_camera_z_reset() -> void
    {
        m_pending_camera_z_reset_count.fetch_add(1);
        Output::send<LogLevel::Warning>(
            STR("[AbioticThirdPersonCpp] Ctrl+Alt+F8 camera Z reset queued for game thread.\n"));
    }

    auto AbioticThirdPersonCpp::request_fixed_yaw_offset_adjust(int steps) -> void
    {
        m_pending_fixed_yaw_offset_steps.fetch_add(steps);
        Output::send<LogLevel::Warning>(
            STR("[AbioticThirdPersonCpp] {}+F5 fixed yaw adjust queued for game thread.\n"),
            steps >= 0 ? STR("Ctrl") : STR("Alt"));
    }

    auto AbioticThirdPersonCpp::request_fixed_yaw_offset_reset() -> void
    {
        m_pending_fixed_yaw_offset_reset_count.fetch_add(1);
        Output::send<LogLevel::Warning>(
            STR("[AbioticThirdPersonCpp] Ctrl+Alt+F5 fixed yaw reset queued for game thread.\n"));
    }

    auto AbioticThirdPersonCpp::on_toggle_requested() -> void
    {
        const auto context = find_player_context();
        if (!context.pawn)
        {
            Output::send<LogLevel::Warning>(STR("[AbioticThirdPersonCpp] F9 skipped: no player pawn.\n"));
            return;
        }

        const auto new_third_person_state = !m_third_person_enabled;
        if (!call_switch_camera_view(context.pawn, new_third_person_state))
        {
            Output::send<LogLevel::Warning>(
                STR("[AbioticThirdPersonCpp] F9 skipped: SwitchCameraView not found on {}.\n"),
                context.pawn->GetFullName());
            return;
        }

        refresh_visibility_helpers(context.pawn, new_third_person_state);
        m_third_person_enabled = new_third_person_state;
        m_native_detours.set_third_person_enabled(m_third_person_enabled);

        Output::send<LogLevel::Warning>(
            STR("[AbioticThirdPersonCpp] F9 toggle -> {}\n"),
            m_third_person_enabled ? STR("third-person") : STR("first-person"));

        if (m_third_person_enabled)
        {
            UObject* movement = get_object_property(context.pawn, STR("CharMoveComp"));
            if (!movement)
            {
                movement = get_object_property(context.pawn, STR("CharacterMovement"));
            }

            m_native_detours.set_local_context(
                reinterpret_cast<std::uint64_t>(context.pawn),
                reinterpret_cast<std::uint64_t>(movement));
            m_camera_relative_movement_enabled = true;
            m_native_detours.set_movement_rewrite_yaw_offset(0.0);
            m_native_detours.set_camera_relative_movement_enabled(true);
            apply_current_facing_offset_preset();
            m_native_detours.install_camera_relative_movement_detour();
            m_native_detours.install_facing_detour();

            apply_third_person_camera_preset(
                context.pawn,
                m_camera_offset_snapshot,
                m_camera_target_arm_length,
                m_camera_relative_x,
                m_camera_relative_y,
                m_camera_relative_z);

            Output::send<LogLevel::Warning>(
                STR("[AbioticThirdPersonCpp] [DECOUPLE] F9 auto-enable state=enabled fixedOffset={:.2f} pawn={} movement={}\n"),
                m_fixed_yaw_offset,
                context.pawn->GetFullName(),
                movement ? movement->GetFullName() : STR("missing"));
        }
        else
        {
            m_camera_relative_movement_enabled = false;
            m_native_detours.set_camera_relative_movement_enabled(false);
            m_native_detours.set_face_rotation_yaw_offset(0.0);
            restore_camera_preset(context.pawn, m_camera_offset_snapshot);
            Output::send<LogLevel::Warning>(
                STR("[AbioticThirdPersonCpp] [DECOUPLE] F9 auto-disable state=disabled.\n"));
        }
    }

    auto AbioticThirdPersonCpp::apply_current_facing_offset_preset() -> void
    {
        m_native_detours.set_face_rotation_yaw_offset(m_fixed_yaw_offset);
    }

    auto AbioticThirdPersonCpp::format_facing_preset_state() const -> std::wstring
    {
        return std::format(L"fixedOffset={:.2f}", m_fixed_yaw_offset);
    }

    auto AbioticThirdPersonCpp::apply_fixed_yaw_offset(const std::wstring& action_label) -> void
    {
        m_native_detours.set_movement_rewrite_yaw_offset(0.0);
        apply_current_facing_offset_preset();

        Output::send<LogLevel::Warning>(
            STR("[AbioticThirdPersonCpp] [DECOUPLE] {} -> {} decouple={} thirdPerson={}\n"),
            action_label,
            format_facing_preset_state(),
            m_camera_relative_movement_enabled ? STR("enabled") : STR("disabled"),
            m_third_person_enabled ? STR("true") : STR("false"));
    }

    auto AbioticThirdPersonCpp::format_camera_preset_state() const -> std::wstring
    {
        return std::format(
            L"arm={:.0f} cameraRel=(X={:.2f}, Y={:.2f}, Z={:.2f})",
            m_camera_target_arm_length,
            m_camera_relative_x,
            m_camera_relative_y,
            m_camera_relative_z);
    }

    auto AbioticThirdPersonCpp::reapply_camera_preset_if_needed(const std::wstring& action_label) -> void
    {
        Output::send<LogLevel::Warning>(
            STR("[AbioticThirdPersonCpp] [CAMERA-PRESET] {} -> {} thirdPerson={}\n"),
            action_label,
            format_camera_preset_state(),
            m_third_person_enabled ? STR("true") : STR("false"));

        if (!m_third_person_enabled)
        {
            return;
        }

        const auto context = find_player_context();
        if (!context.pawn)
        {
            Output::send<LogLevel::Warning>(
                STR("[AbioticThirdPersonCpp] [CAMERA-PRESET] live reapply skipped: no player pawn.\n"));
            return;
        }

        apply_third_person_camera_preset(
            context.pawn,
            m_camera_offset_snapshot,
            m_camera_target_arm_length,
            m_camera_relative_x,
            m_camera_relative_y,
            m_camera_relative_z);
    }

    auto AbioticThirdPersonCpp::on_target_arm_length_adjust_requested(int steps) -> void
    {
        if (steps == 0)
        {
            return;
        }

        const auto delta = static_cast<float>(steps) * kTargetArmLengthStep;
        const auto next_value = m_camera_target_arm_length + delta;
        m_camera_target_arm_length = next_value < kMinTargetArmLength ? kMinTargetArmLength : next_value;
        reapply_camera_preset_if_needed(std::format(L"TargetArmLength {:+.0f}", delta));
    }

    auto AbioticThirdPersonCpp::on_camera_y_adjust_requested(int steps) -> void
    {
        if (steps == 0)
        {
            return;
        }

        const auto delta = static_cast<double>(steps) * kCameraYStep;
        m_camera_relative_y += delta;
        reapply_camera_preset_if_needed(std::format(L"RelativeLocation.Y {:+.0f}", delta));
    }

    auto AbioticThirdPersonCpp::on_camera_z_adjust_requested(int steps) -> void
    {
        if (steps == 0)
        {
            return;
        }

        const auto delta = static_cast<double>(steps) * kCameraZStep;
        m_camera_relative_z += delta;
        reapply_camera_preset_if_needed(std::format(L"RelativeLocation.Z {:+.0f}", delta));
    }

    auto AbioticThirdPersonCpp::on_camera_preset_reset_requested() -> void
    {
        m_camera_target_arm_length = kBaselineTargetArmLength;
        m_camera_relative_x = kBaselineCameraRelativeX;
        m_camera_relative_y = kBaselineCameraRelativeY;
        m_camera_relative_z = kBaselineCameraRelativeZ;
        m_fixed_yaw_offset = 0.0;
        apply_fixed_yaw_offset(STR("Fixed yaw reset by full preset reset"));
        reapply_camera_preset_if_needed(STR("Reset baseline"));
    }

    auto AbioticThirdPersonCpp::on_target_arm_length_reset_requested() -> void
    {
        m_camera_target_arm_length = kBaselineTargetArmLength;
        reapply_camera_preset_if_needed(STR("TargetArmLength reset"));
    }

    auto AbioticThirdPersonCpp::on_camera_y_reset_requested() -> void
    {
        m_camera_relative_y = kBaselineCameraRelativeY;
        reapply_camera_preset_if_needed(STR("RelativeLocation.Y reset"));
    }

    auto AbioticThirdPersonCpp::on_camera_z_reset_requested() -> void
    {
        m_camera_relative_z = kBaselineCameraRelativeZ;
        reapply_camera_preset_if_needed(STR("RelativeLocation.Z reset"));
    }

    auto AbioticThirdPersonCpp::on_fixed_yaw_offset_adjust_requested(int steps) -> void
    {
        if (steps == 0)
        {
            return;
        }

        const auto delta = static_cast<double>(steps) * kFixedYawOffsetStep;
        m_fixed_yaw_offset += delta;
        apply_fixed_yaw_offset(std::format(L"Fixed yaw {:+.0f}", delta));
    }

    auto AbioticThirdPersonCpp::on_fixed_yaw_offset_reset_requested() -> void
    {
        m_fixed_yaw_offset = 0.0;
        apply_fixed_yaw_offset(STR("Fixed yaw reset"));
    }
} // namespace RC::AbioticThirdPersonCpp
