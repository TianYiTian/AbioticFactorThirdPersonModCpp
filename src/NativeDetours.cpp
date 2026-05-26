#include <NativeDetours.hpp>

#include <atomic>
#include <bit>
#include <cmath>
#include <format>
#include <memory>
#include <string>

#include <DynamicOutput/Output.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/Core/Windows/WindowsHWrapper.hpp>
#include <Unreal/Rotator.hpp>
#include <Unreal/UObject.hpp>

#pragma push_macro("ensure")
#undef ensure
#include <polyhook2/Detour/x64Detour.hpp>
#pragma pop_macro("ensure")

namespace
{
    constexpr std::uint64_t kAbioticCharacterFaceRotationRva = 0x046A1120;
    constexpr std::uint64_t kPawnAddMovementInputRva = 0x03A05C70;
    constexpr double kPi = 3.14159265358979323846;
    constexpr double kMovementRewriteDeadZone = 0.05;
    constexpr double kMovementRewriteComponentDeadZone = 0.15;

    using FaceRotationFn = void (*)(void* self, RC::Unreal::FRotator new_rotation, float delta_seconds);
    using AddMovementInputFn =
        void (*)(void* self, const RC::Unreal::FVector& world_direction, float scale_value, bool b_force);

    std::uint64_t g_abiotic_face_rotation_trampoline{0};
    std::uint64_t g_pawn_add_movement_input_trampoline{0};

    std::atomic<std::uint32_t> g_abiotic_face_rotation_install_thread_id{0};
    std::atomic<std::uint64_t> g_local_face_rotation_hit_count{0};
    std::atomic<std::uint64_t> g_local_pawn_add_movement_input_hit_count{0};
    std::atomic<std::uint64_t> g_expected_local_pawn_address{0};
    std::atomic<std::uint64_t> g_expected_local_movement_address{0};
    std::atomic<bool> g_native_write_third_person_enabled{false};
    std::atomic<bool> g_camera_relative_movement_enabled{false};
    std::atomic<double> g_movement_rewrite_yaw_offset_degrees{0.0};
    std::atomic<std::uint64_t> g_camera_relative_movement_rewrite_count{0};
    std::atomic<bool> g_face_rotation_yaw_offset_enabled{false};
    std::atomic<double> g_face_rotation_yaw_offset_degrees{0.0};
    std::atomic<std::uint64_t> g_face_rotation_rewrite_count{0};

    auto current_thread_id() -> std::uint32_t
    {
        return ::GetCurrentThreadId();
    }

    auto current_module_base_address() -> std::uint64_t
    {
        const auto module = ::GetModuleHandleW(nullptr);
        return module ? reinterpret_cast<std::uint64_t>(module) : 0;
    }

    auto resolve_game_address(std::uint64_t rva) -> std::uint64_t
    {
        const auto base = current_module_base_address();
        return base == 0 ? 0 : base + rva;
    }

    auto resolve_abiotic_character_face_rotation_address() -> std::uint64_t
    {
        return resolve_game_address(kAbioticCharacterFaceRotationRva);
    }

    auto resolve_pawn_add_movement_input_address() -> std::uint64_t
    {
        return resolve_game_address(kPawnAddMovementInputRva);
    }

    auto should_log_face_rotation_hit(std::uint64_t count) -> bool
    {
        return count <= 16 || count % 120 == 1;
    }

    auto should_log_movement_hit(std::uint64_t count) -> bool
    {
        return count <= 16 || count % 120 == 1;
    }

    template <typename T>
    auto guarded_read(const void* address, T& out_value) -> bool
    {
        if (!address)
        {
            return false;
        }

#if defined(_WIN32) && defined(_MSC_VER)
        __try
        {
            out_value = *reinterpret_cast<const T*>(address);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
#else
        out_value = *reinterpret_cast<const T*>(address);
        return true;
#endif
    }

    template <typename T>
    auto read_object_property_value(RC::Unreal::UObject* object, const wchar_t* property_name, T& out_value) -> bool
    {
        if (!object)
        {
            return false;
        }

        auto* value = object->GetValuePtrByPropertyNameInChain<T>(property_name);
        return value && guarded_read(value, out_value);
    }

    auto make_vector(double x, double y, double z) -> RC::Unreal::FVector
    {
        RC::Unreal::FVector result{};
        result.SetX(x);
        result.SetY(y);
        result.SetZ(z);
        return result;
    }

    auto radians(double degrees) -> double
    {
        return degrees * kPi / 180.0;
    }

    auto dot_xy(const RC::Unreal::FVector& lhs, const RC::Unreal::FVector& rhs) -> double
    {
        return lhs.X() * rhs.X() + lhs.Y() * rhs.Y();
    }

    auto format_vector(const RC::Unreal::FVector& vector) -> std::wstring
    {
        return std::format(L"X={:.2f} Y={:.2f} Z={:.2f}", vector.X(), vector.Y(), vector.Z());
    }

    auto normalize_xy(const RC::Unreal::FVector& input, RC::Unreal::FVector& out_value) -> bool
    {
        const auto length = std::sqrt(input.X() * input.X() + input.Y() * input.Y());
        if (length <= kMovementRewriteDeadZone)
        {
            out_value = make_vector(0.0, 0.0, 0.0);
            return false;
        }

        out_value = make_vector(input.X() / length, input.Y() / length, 0.0);
        return true;
    }

    auto forward_from_yaw(double yaw) -> RC::Unreal::FVector
    {
        const auto yaw_radians = radians(yaw);
        return make_vector(std::cos(yaw_radians), std::sin(yaw_radians), 0.0);
    }

    auto right_from_forward_xy(const RC::Unreal::FVector& forward) -> RC::Unreal::FVector
    {
        return make_vector(-forward.Y(), forward.X(), 0.0);
    }

    auto try_read_control_yaw_from_pawn(RC::Unreal::UObject* pawn, double& out_yaw) -> bool
    {
        if (!pawn)
        {
            return false;
        }

        auto* controller_ptr = pawn->GetValuePtrByPropertyNameInChain<RC::Unreal::UObject*>(STR("Controller"));
        auto* controller = controller_ptr ? *controller_ptr : nullptr;
        RC::Unreal::FRotator control_rotation{};
        if (!read_object_property_value(controller, STR("ControlRotation"), control_rotation))
        {
            return false;
        }

        out_yaw = control_rotation.GetYaw();
        return true;
    }

    auto try_read_actor_yaw(RC::Unreal::UObject* pawn, double& out_yaw) -> bool
    {
        if (!pawn)
        {
            return false;
        }

        auto* actor = static_cast<RC::Unreal::AActor*>(pawn);
        out_yaw = actor->K2_GetActorRotation().GetYaw();
        return true;
    }

    auto rebase_actor_relative_direction_to_control_yaw(
        RC::Unreal::UObject* pawn,
        const RC::Unreal::FVector& world_direction,
        RC::Unreal::FVector& out_direction,
        double& out_actor_yaw,
        double& out_control_yaw,
        double& out_basis_yaw,
        double& out_yaw_offset,
        double& out_forward_component,
        double& out_right_component) -> bool
    {
        if (!g_native_write_third_person_enabled.load() || !g_camera_relative_movement_enabled.load())
        {
            return false;
        }

        RC::Unreal::FVector original_direction{};
        if (!normalize_xy(world_direction, original_direction))
        {
            return false;
        }

        if (!try_read_actor_yaw(pawn, out_actor_yaw) || !try_read_control_yaw_from_pawn(pawn, out_control_yaw))
        {
            return false;
        }

        out_yaw_offset = g_movement_rewrite_yaw_offset_degrees.load();
        out_basis_yaw = out_control_yaw + out_yaw_offset;
        const auto actor_forward = forward_from_yaw(out_actor_yaw);
        const auto actor_right = right_from_forward_xy(actor_forward);
        out_forward_component = dot_xy(original_direction, actor_forward);
        out_right_component = dot_xy(original_direction, actor_right);

        if (std::abs(out_forward_component) < kMovementRewriteComponentDeadZone &&
            std::abs(out_right_component) < kMovementRewriteComponentDeadZone)
        {
            return false;
        }

        const auto basis_forward = forward_from_yaw(out_basis_yaw);
        const auto basis_right = right_from_forward_xy(basis_forward);
        const auto rebased = make_vector(
            basis_forward.X() * out_forward_component + basis_right.X() * out_right_component,
            basis_forward.Y() * out_forward_component + basis_right.Y() * out_right_component,
            0.0);

        return normalize_xy(rebased, out_direction);
    }

    void hooked_abiotic_character_face_rotation(void* self, RC::Unreal::FRotator new_rotation, float delta_seconds)
    {
        const auto self_address = reinterpret_cast<std::uint64_t>(self);
        const auto expected_local_pawn_address = g_expected_local_pawn_address.load();
        const auto original = std::bit_cast<FaceRotationFn>(g_abiotic_face_rotation_trampoline);
        if (expected_local_pawn_address != 0 && self_address != expected_local_pawn_address)
        {
            original(self, new_rotation, delta_seconds);
            return;
        }

        const auto count = g_local_face_rotation_hit_count.fetch_add(1) + 1;
        auto rewritten_rotation = new_rotation;
        const auto input_yaw = new_rotation.GetYaw();
        const auto apply_facing_offset =
            g_native_write_third_person_enabled.load() &&
            g_camera_relative_movement_enabled.load() &&
            g_face_rotation_yaw_offset_enabled.load();
        const auto facing_offset = apply_facing_offset ? g_face_rotation_yaw_offset_degrees.load() : 0.0;

        if (apply_facing_offset)
        {
            rewritten_rotation.SetYaw(input_yaw + facing_offset);
        }

        auto* actor = reinterpret_cast<RC::Unreal::AActor*>(self);
        const auto actor_rotation_before = actor ? actor->K2_GetActorRotation() : RC::Unreal::FRotator{};

        if (should_log_face_rotation_hit(count))
        {
            RC::Output::send<RC::LogLevel::Warning>(
                STR("[AbioticThirdPersonCpp] [FACING] hit count={} thread={} self=0x{:016X} actorYawBefore={:.2f} inputYaw={:.2f} rewrittenYaw={:.2f} offset={:.2f} applied={} delta={:.4f}\n"),
                count,
                current_thread_id(),
                self_address,
                actor_rotation_before.GetYaw(),
                input_yaw,
                rewritten_rotation.GetYaw(),
                facing_offset,
                apply_facing_offset ? STR("true") : STR("false"),
                delta_seconds);
        }

        original(self, rewritten_rotation, delta_seconds);

        if (apply_facing_offset)
        {
            const auto actor_rotation_after = actor ? actor->K2_GetActorRotation() : RC::Unreal::FRotator{};
            const auto rewrite_count = g_face_rotation_rewrite_count.fetch_add(1) + 1;
            if (rewrite_count <= 16 || rewrite_count % 120 == 1)
            {
                RC::Output::send<RC::LogLevel::Warning>(
                    STR("[AbioticThirdPersonCpp] [FACING] rewrite={} faceCount={} thread={} self=0x{:016X} actorYawBefore={:.2f} actorYawAfter={:.2f} inputYaw={:.2f} rewrittenYaw={:.2f} offset={:.2f} thirdPersonGate={} movementGate={}\n"),
                    rewrite_count,
                    count,
                    current_thread_id(),
                    self_address,
                    actor_rotation_before.GetYaw(),
                    actor_rotation_after.GetYaw(),
                    input_yaw,
                    rewritten_rotation.GetYaw(),
                    facing_offset,
                    g_native_write_third_person_enabled.load() ? STR("true") : STR("false"),
                    g_camera_relative_movement_enabled.load() ? STR("true") : STR("false"));
            }
        }
    }

    void hooked_pawn_add_movement_input(
        void* self,
        const RC::Unreal::FVector& world_direction,
        float scale_value,
        bool b_force)
    {
        const auto self_address = reinterpret_cast<std::uint64_t>(self);
        const auto expected_local_pawn_address = g_expected_local_pawn_address.load();
        const auto original = std::bit_cast<AddMovementInputFn>(g_pawn_add_movement_input_trampoline);
        if (expected_local_pawn_address != 0 && self_address != expected_local_pawn_address)
        {
            original(self, world_direction, scale_value, b_force);
            return;
        }

        const auto count = g_local_pawn_add_movement_input_hit_count.fetch_add(1) + 1;
        auto* pawn = reinterpret_cast<RC::Unreal::UObject*>(self);
        auto rewritten_direction = world_direction;
        auto actor_yaw = 0.0;
        auto control_yaw = 0.0;
        auto basis_yaw = 0.0;
        auto yaw_offset = 0.0;
        auto forward_component = 0.0;
        auto right_component = 0.0;
        const auto should_attempt_rewrite = std::abs(static_cast<double>(scale_value)) > kMovementRewriteDeadZone;
        const auto rewrote_direction =
            should_attempt_rewrite &&
            rebase_actor_relative_direction_to_control_yaw(
                pawn,
                world_direction,
                rewritten_direction,
                actor_yaw,
                control_yaw,
                basis_yaw,
                yaw_offset,
                forward_component,
                right_component);

        if (rewrote_direction)
        {
            const auto rewrite_count = g_camera_relative_movement_rewrite_count.fetch_add(1) + 1;
            if (rewrite_count <= 16 || rewrite_count % 120 == 1)
            {
                RC::Output::send<RC::LogLevel::Warning>(
                    STR("[AbioticThirdPersonCpp] [DECOUPLE] movement rewrite={} addMoveCount={} thread={} self=0x{:016X} actorYaw={:.2f} controlYaw={:.2f} basisYaw={:.2f} yawOffset={:.2f} actorForward={:.3f} actorRight={:.3f} before={} after={} scale={:.3f} force={}\n"),
                    rewrite_count,
                    count,
                    current_thread_id(),
                    self_address,
                    actor_yaw,
                    control_yaw,
                    basis_yaw,
                    yaw_offset,
                    forward_component,
                    right_component,
                    format_vector(world_direction),
                    format_vector(rewritten_direction),
                    scale_value,
                    b_force ? STR("true") : STR("false"));
            }
        }
        else if (count <= 3)
        {
            RC::Output::send<RC::LogLevel::Warning>(
                STR("[AbioticThirdPersonCpp] [DECOUPLE] movement pass count={} thread={} self=0x{:016X} dir={} scale={:.3f} force={} thirdPersonGate={} movementGate={}\n"),
                count,
                current_thread_id(),
                self_address,
                format_vector(world_direction),
                scale_value,
                b_force ? STR("true") : STR("false"),
                g_native_write_third_person_enabled.load() ? STR("true") : STR("false"),
                g_camera_relative_movement_enabled.load() ? STR("true") : STR("false"));
        }

        original(self, rewritten_direction, scale_value, b_force);
    }
}

namespace RC::AbioticThirdPersonCpp
{
    struct NativeDetours::Impl
    {
        struct DetourSlot
        {
            bool installed{false};
            std::wstring installed_label{};
            std::uint64_t target_address{0};
            std::uint64_t trampoline_address{0};
            std::unique_ptr<PLH::x64Detour> detour{};
        };

        DetourSlot facing_detour{};
        DetourSlot pawn_add_movement_input_detour{};

        auto install_detour(
            DetourSlot& slot,
            const wchar_t* log_prefix,
            const wchar_t* label,
            std::uint64_t target_address,
            std::uint64_t hook_address,
            std::uint64_t* trampoline_storage) -> bool;
    };

    NativeDetours::NativeDetours() : m_impl(std::make_unique<Impl>())
    {
    }

    NativeDetours::~NativeDetours() = default;

    auto NativeDetours::install_facing_detour() -> void
    {
        g_abiotic_face_rotation_install_thread_id.store(current_thread_id());
        const auto target = resolve_abiotic_character_face_rotation_address();
        if (target == 0)
        {
            Output::send<RC::LogLevel::Warning>(
                STR("[AbioticThirdPersonCpp] [FACING] install skipped: AAbioticCharacter::FaceRotation address unresolved.\n"));
            return;
        }

        m_impl->install_detour(
            m_impl->facing_detour,
            STR("[FACING]"),
            STR("AAbioticCharacter::FaceRotation"),
            target,
            std::bit_cast<std::uint64_t>(&hooked_abiotic_character_face_rotation),
            &g_abiotic_face_rotation_trampoline);
    }

    auto NativeDetours::install_camera_relative_movement_detour() -> void
    {
        const auto target = resolve_pawn_add_movement_input_address();
        if (target == 0)
        {
            Output::send<RC::LogLevel::Warning>(
                STR("[AbioticThirdPersonCpp] [DECOUPLE] install skipped: APawn::AddMovementInput address unresolved.\n"));
            return;
        }

        m_impl->install_detour(
            m_impl->pawn_add_movement_input_detour,
            STR("[DECOUPLE]"),
            STR("APawn::AddMovementInput"),
            target,
            std::bit_cast<std::uint64_t>(&hooked_pawn_add_movement_input),
            &g_pawn_add_movement_input_trampoline);
    }

    auto NativeDetours::set_local_context(std::uint64_t local_pawn_address, std::uint64_t local_movement_address)
        -> void
    {
        g_expected_local_pawn_address.store(local_pawn_address);
        g_expected_local_movement_address.store(local_movement_address);
        g_local_face_rotation_hit_count.store(0);
        g_local_pawn_add_movement_input_hit_count.store(0);

        const auto local_pawn_text =
            local_pawn_address != 0 ? std::format(L"0x{:016X}", local_pawn_address) : std::wstring(L"null");
        const auto local_movement_text =
            local_movement_address != 0 ? std::format(L"0x{:016X}", local_movement_address) : std::wstring(L"null");

        Output::send<RC::LogLevel::Warning>(
            STR("[AbioticThirdPersonCpp] [DECOUPLE] context localPawn={} localMovement={}\n"),
            local_pawn_text,
            local_movement_text);
    }

    auto NativeDetours::set_third_person_enabled(bool enabled) -> void
    {
        const auto previous = g_native_write_third_person_enabled.exchange(enabled);
        if (previous == enabled)
        {
            return;
        }

        Output::send<RC::LogLevel::Warning>(
            STR("[AbioticThirdPersonCpp] [DECOUPLE] third-person gate -> {}\n"),
            enabled ? STR("enabled") : STR("disabled"));
    }

    auto NativeDetours::set_camera_relative_movement_enabled(bool enabled) -> void
    {
        const auto previous = g_camera_relative_movement_enabled.exchange(enabled);
        if (previous == enabled)
        {
            return;
        }

        g_camera_relative_movement_rewrite_count.store(0);

        Output::send<RC::LogLevel::Warning>(
            STR("[AbioticThirdPersonCpp] [DECOUPLE] movement compensation -> {} thirdPersonGate={}\n"),
            enabled ? STR("enabled") : STR("disabled"),
            g_native_write_third_person_enabled.load() ? STR("true") : STR("false"));
    }

    auto NativeDetours::set_movement_rewrite_yaw_offset(double yaw_offset_degrees) -> void
    {
        const auto previous = g_movement_rewrite_yaw_offset_degrees.exchange(yaw_offset_degrees);
        g_camera_relative_movement_rewrite_count.store(0);

        Output::send<RC::LogLevel::Warning>(
            STR("[AbioticThirdPersonCpp] [DECOUPLE] movement rewrite yaw offset -> {:.2f} previous={:.2f} thirdPersonGate={} movementGate={}\n"),
            yaw_offset_degrees,
            previous,
            g_native_write_third_person_enabled.load() ? STR("true") : STR("false"),
            g_camera_relative_movement_enabled.load() ? STR("true") : STR("false"));
    }

    auto NativeDetours::set_face_rotation_yaw_offset(double yaw_offset_degrees) -> void
    {
        const auto previous = g_face_rotation_yaw_offset_degrees.exchange(yaw_offset_degrees);
        const auto enabled = std::abs(yaw_offset_degrees) > 0.01;
        const auto previous_enabled = g_face_rotation_yaw_offset_enabled.exchange(enabled);
        g_face_rotation_rewrite_count.store(0);

        Output::send<RC::LogLevel::Warning>(
            STR("[AbioticThirdPersonCpp] [FACING] yaw offset -> {:.2f} previous={:.2f} enabled={} previousEnabled={} thirdPersonGate={} movementGate={}\n"),
            yaw_offset_degrees,
            previous,
            enabled ? STR("true") : STR("false"),
            previous_enabled ? STR("true") : STR("false"),
            g_native_write_third_person_enabled.load() ? STR("true") : STR("false"),
            g_camera_relative_movement_enabled.load() ? STR("true") : STR("false"));
    }

    auto NativeDetours::Impl::install_detour(
        DetourSlot& slot,
        const wchar_t* log_prefix,
        const wchar_t* label,
        std::uint64_t target_address,
        std::uint64_t hook_address,
        std::uint64_t* trampoline_storage) -> bool
    {
        if (slot.installed)
        {
            Output::send<RC::LogLevel::Warning>(
                STR("[AbioticThirdPersonCpp] {} skipped: already installed label={} target=0x{:016X}\n"),
                log_prefix,
                slot.installed_label,
                slot.target_address);
            return false;
        }

        if (target_address == 0 || hook_address == 0 || !trampoline_storage)
        {
            Output::send<RC::LogLevel::Warning>(
                STR("[AbioticThirdPersonCpp] {} skipped: invalid address label={} target=0x{:016X} hook=0x{:016X}\n"),
                log_prefix,
                label,
                target_address,
                hook_address);
            return false;
        }

        slot.installed_label = label;
        slot.target_address = target_address;
        slot.detour = std::make_unique<PLH::x64Detour>(target_address, hook_address, trampoline_storage);
        const auto hooked = slot.detour->hook();
        slot.trampoline_address = *trampoline_storage;
        slot.installed = hooked;

        Output::send<RC::LogLevel::Warning>(
            STR("[AbioticThirdPersonCpp] {} install label={} hooked={} target=0x{:016X} hook=0x{:016X} trampoline=0x{:016X}\n"),
            log_prefix,
            label,
            hooked ? STR("true") : STR("false"),
            target_address,
            hook_address,
            slot.trampoline_address);

        return hooked;
    }
} // namespace RC::AbioticThirdPersonCpp
