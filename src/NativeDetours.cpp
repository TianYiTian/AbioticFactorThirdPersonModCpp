#include <NativeDetours.hpp>

#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <format>
#include <memory>
#include <string>

#include <DynamicOutput/Output.hpp>
#include <Unreal/Core/Windows/WindowsHWrapper.hpp>
#include <Unreal/Rotator.hpp>
#include <Unreal/UnrealCoreStructs.hpp>

#pragma push_macro("ensure")
#undef ensure
#include <polyhook2/Detour/x64Detour.hpp>
#pragma pop_macro("ensure")

namespace
{
    constexpr std::uint64_t kAbioticCharacterFaceRotationRva = 0x046A2100;
    constexpr std::uint64_t kPawnAddMovementInputRva = 0x03A0B700;
    constexpr std::array<std::uint8_t, 16> kAbioticCharacterFaceRotationSignature{
            0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x7C, 0x24, 0x18, 0x55, 0x48, 0x8D, 0x6C, 0x24, 0xA9};
    constexpr std::array<std::uint8_t, 16> kPawnAddMovementInputSignature{0x48, 0x8B, 0xC4, 0x48, 0x89, 0x70, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x70, 0x0F, 0x29, 0x70, 0xE8};
    constexpr double kPi = 3.14159265358979323846;
    constexpr double kMovementRewriteDeadZone = 0.05;
    constexpr double kMovementRewriteComponentDeadZone = 0.15;

    using FaceRotationFn = void (*)(void* self, RC::Unreal::FRotator new_rotation, float delta_seconds);
    using AddMovementInputFn = void (*)(void* self, const RC::Unreal::FVector& world_direction, float scale_value, bool b_force);

    std::uint64_t g_abiotic_face_rotation_trampoline{0};
    std::uint64_t g_pawn_add_movement_input_trampoline{0};

    enum class NativeHookLifecycle : std::uint8_t
    {
        Running,
        Draining,
        Detached,
    };

    std::atomic<NativeHookLifecycle> g_native_hook_lifecycle{NativeHookLifecycle::Detached};
    std::atomic<std::uint32_t> g_active_native_hook_calls{0};
    constexpr std::uint64_t kTrampolineAdmissionClosed = std::uint64_t{1} << 63;
    constexpr std::uint64_t kTrampolineAdmissionCountMask = ~kTrampolineAdmissionClosed;
    std::atomic<std::uint64_t> g_trampoline_admission{kTrampolineAdmissionClosed};
    std::atomic<std::uint64_t> g_abiotic_face_rotation_target{0};
    std::atomic<std::uint64_t> g_pawn_add_movement_input_target{0};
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
    std::atomic<std::uint64_t> g_cached_yaw_sequence{0};
    std::atomic<bool> g_cached_yaw_valid{false};
    std::atomic<double> g_cached_control_yaw_degrees{0.0};
    std::atomic<double> g_cached_actor_yaw_degrees{0.0};

    class NativeHookCallGuard
    {
      public:
        NativeHookCallGuard() noexcept
        {
            g_active_native_hook_calls.fetch_add(1, std::memory_order_acq_rel);

            auto admission = g_trampoline_admission.load(std::memory_order_acquire);
            while ((admission & kTrampolineAdmissionClosed) == 0)
            {
                if (g_trampoline_admission.compare_exchange_weak(admission, admission + 1, std::memory_order_acq_rel, std::memory_order_acquire))
                {
                    m_uses_trampoline = true;
                    break;
                }
            }
        }

        ~NativeHookCallGuard()
        {
            if (m_uses_trampoline)
            {
                g_trampoline_admission.fetch_sub(1, std::memory_order_acq_rel);
            }
            g_active_native_hook_calls.fetch_sub(1, std::memory_order_acq_rel);
        }

        NativeHookCallGuard(const NativeHookCallGuard&) = delete;
        auto operator=(const NativeHookCallGuard&) -> NativeHookCallGuard& = delete;

        [[nodiscard]] auto uses_trampoline() const noexcept -> bool
        {
            return m_uses_trampoline;
        }

        auto wait_until_detached() const noexcept -> void
        {
            while (g_native_hook_lifecycle.load(std::memory_order_acquire) == NativeHookLifecycle::Draining)
            {
                ::SwitchToThread();
            }
        }

      private:
        bool m_uses_trampoline{false};
    };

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

    template <std::size_t Size>
    auto matches_code_signature(std::uint64_t address, const std::array<std::uint8_t, Size>& signature) -> bool
    {
        for (std::size_t index = 0; index < Size; ++index)
        {
            std::uint8_t actual_byte{};
            if (!guarded_read(reinterpret_cast<const void*>(address + index), actual_byte) || actual_byte != signature[index])
            {
                return false;
            }
        }

        return true;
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

    auto normalize_xy(const RC::Unreal::FVector& input, RC::Unreal::FVector& out_value) -> bool
    {
        const auto x = input.X();
        const auto y = input.Y();
        if (!std::isfinite(x) || !std::isfinite(y))
        {
            return false;
        }

        const auto length = std::sqrt(x * x + y * y);
        if (!std::isfinite(length) || length <= kMovementRewriteDeadZone)
        {
            out_value = make_vector(0.0, 0.0, 0.0);
            return false;
        }

        out_value = make_vector(x / length, y / length, 0.0);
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

    auto begin_yaw_cache_write() noexcept -> std::uint64_t
    {
        auto sequence = g_cached_yaw_sequence.load(std::memory_order_relaxed);
        for (;;)
        {
            if ((sequence & 1U) != 0)
            {
                sequence = g_cached_yaw_sequence.load(std::memory_order_acquire);
                continue;
            }

            if (g_cached_yaw_sequence.compare_exchange_weak(sequence, sequence + 1, std::memory_order_acquire, std::memory_order_relaxed))
            {
                return sequence + 1;
            }
        }
    }

    auto end_yaw_cache_write(std::uint64_t write_sequence) noexcept -> void
    {
        g_cached_yaw_sequence.store(write_sequence + 1, std::memory_order_release);
    }

    auto clear_cached_yaws() noexcept -> void
    {
        const auto write_sequence = begin_yaw_cache_write();
        g_cached_yaw_valid.store(false, std::memory_order_relaxed);
        g_cached_control_yaw_degrees.store(0.0, std::memory_order_relaxed);
        g_cached_actor_yaw_degrees.store(0.0, std::memory_order_relaxed);
        end_yaw_cache_write(write_sequence);
    }

    auto cache_yaws(double control_yaw, double actor_yaw) noexcept -> void
    {
        if (!std::isfinite(control_yaw) || !std::isfinite(actor_yaw))
        {
            clear_cached_yaws();
            return;
        }

        const auto write_sequence = begin_yaw_cache_write();
        g_cached_yaw_valid.store(false, std::memory_order_relaxed);
        g_cached_control_yaw_degrees.store(control_yaw, std::memory_order_relaxed);
        g_cached_actor_yaw_degrees.store(actor_yaw, std::memory_order_relaxed);
        g_cached_yaw_valid.store(true, std::memory_order_relaxed);
        end_yaw_cache_write(write_sequence);
    }

    auto try_load_cached_yaws(double& out_control_yaw, double& out_actor_yaw) noexcept -> bool
    {
        for (unsigned attempt = 0; attempt < 3; ++attempt)
        {
            const auto begin_sequence = g_cached_yaw_sequence.load(std::memory_order_acquire);
            if ((begin_sequence & 1U) != 0)
            {
                continue;
            }

            const auto valid = g_cached_yaw_valid.load(std::memory_order_relaxed);
            const auto control_yaw = g_cached_control_yaw_degrees.load(std::memory_order_relaxed);
            const auto actor_yaw = g_cached_actor_yaw_degrees.load(std::memory_order_relaxed);
            const auto end_sequence = g_cached_yaw_sequence.load(std::memory_order_acquire);

            if (begin_sequence == end_sequence && valid && std::isfinite(control_yaw) && std::isfinite(actor_yaw))
            {
                out_control_yaw = control_yaw;
                out_actor_yaw = actor_yaw;
                return true;
            }
        }

        return false;
    }

    auto reset_native_hook_stats() noexcept -> void
    {
        g_local_face_rotation_hit_count.store(0, std::memory_order_relaxed);
        g_face_rotation_rewrite_count.store(0, std::memory_order_relaxed);
        g_local_pawn_add_movement_input_hit_count.store(0, std::memory_order_relaxed);
        g_camera_relative_movement_rewrite_count.store(0, std::memory_order_relaxed);
    }

    auto report_and_reset_native_hook_stats(const wchar_t* reason) -> void
    {
        const auto face_calls = g_local_face_rotation_hit_count.exchange(0, std::memory_order_relaxed);
        const auto face_rewrites = g_face_rotation_rewrite_count.exchange(0, std::memory_order_relaxed);
        const auto movement_calls = g_local_pawn_add_movement_input_hit_count.exchange(0, std::memory_order_relaxed);
        const auto movement_rewrites = g_camera_relative_movement_rewrite_count.exchange(0, std::memory_order_relaxed);

        if (face_calls == 0 && face_rewrites == 0 && movement_calls == 0 && movement_rewrites == 0)
        {
            return;
        }

        RC::Output::send<RC::LogLevel::Warning>(
                STR("[AbioticThirdPersonCpp] [STABILITY] {} summary faceCalls={} faceRewrites={} movementCalls={} movementRewrites={}\n"),
                reason,
                face_calls,
                face_rewrites,
                movement_calls,
                movement_rewrites);
    }

    auto rebase_actor_relative_direction_to_control_yaw(const RC::Unreal::FVector& world_direction, RC::Unreal::FVector& out_direction) -> bool
    {
        if (!g_native_write_third_person_enabled.load(std::memory_order_acquire) || !g_camera_relative_movement_enabled.load(std::memory_order_acquire))
        {
            return false;
        }

        RC::Unreal::FVector original_direction{};
        if (!normalize_xy(world_direction, original_direction))
        {
            return false;
        }

        auto control_yaw = 0.0;
        auto actor_yaw = 0.0;
        if (!try_load_cached_yaws(control_yaw, actor_yaw))
        {
            return false;
        }

        const auto yaw_offset = g_movement_rewrite_yaw_offset_degrees.load(std::memory_order_relaxed);
        const auto basis_yaw = control_yaw + yaw_offset;
        if (!std::isfinite(yaw_offset) || !std::isfinite(basis_yaw))
        {
            return false;
        }

        const auto actor_forward = forward_from_yaw(actor_yaw);
        const auto actor_right = right_from_forward_xy(actor_forward);
        const auto forward_component = dot_xy(original_direction, actor_forward);
        const auto right_component = dot_xy(original_direction, actor_right);

        if (!std::isfinite(forward_component) || !std::isfinite(right_component) ||
            (std::abs(forward_component) < kMovementRewriteComponentDeadZone && std::abs(right_component) < kMovementRewriteComponentDeadZone))
        {
            return false;
        }

        const auto basis_forward = forward_from_yaw(basis_yaw);
        const auto basis_right = right_from_forward_xy(basis_forward);
        const auto rebased = make_vector(basis_forward.X() * forward_component + basis_right.X() * right_component,
                                         basis_forward.Y() * forward_component + basis_right.Y() * right_component,
                                         0.0);

        return normalize_xy(rebased, out_direction);
    }

    void hooked_abiotic_character_face_rotation(void* self, RC::Unreal::FRotator new_rotation, float delta_seconds)
    {
        NativeHookCallGuard hook_call{};
        if (!hook_call.uses_trampoline())
        {
            hook_call.wait_until_detached();
            const auto target = g_abiotic_face_rotation_target.load(std::memory_order_acquire);
            if (target != 0)
            {
                std::bit_cast<FaceRotationFn>(target)(self, new_rotation, delta_seconds);
            }
            return;
        }

        const auto self_address = reinterpret_cast<std::uint64_t>(self);
        const auto expected_local_pawn_address = g_expected_local_pawn_address.load(std::memory_order_acquire);
        const auto original = std::bit_cast<FaceRotationFn>(g_abiotic_face_rotation_trampoline);
        if (expected_local_pawn_address == 0 || self_address != expected_local_pawn_address)
        {
            original(self, new_rotation, delta_seconds);
            return;
        }

        g_local_face_rotation_hit_count.fetch_add(1, std::memory_order_relaxed);
        auto rewritten_rotation = new_rotation;
        const auto input_yaw = new_rotation.GetYaw();
        const auto native_enabled = g_native_write_third_person_enabled.load(std::memory_order_acquire);
        const auto movement_enabled = g_camera_relative_movement_enabled.load(std::memory_order_acquire);
        if (!native_enabled || !movement_enabled)
        {
            original(self, new_rotation, delta_seconds);
            return;
        }

        if (!std::isfinite(input_yaw) || !std::isfinite(new_rotation.GetPitch()) || !std::isfinite(new_rotation.GetRoll()) ||
            !std::isfinite(static_cast<double>(delta_seconds)))
        {
            clear_cached_yaws();
            original(self, new_rotation, delta_seconds);
            return;
        }

        const auto apply_facing_offset = g_face_rotation_yaw_offset_enabled.load(std::memory_order_relaxed);
        const auto facing_offset = apply_facing_offset ? g_face_rotation_yaw_offset_degrees.load(std::memory_order_relaxed) : 0.0;
        const auto rewritten_yaw = input_yaw + facing_offset;

        if (!std::isfinite(facing_offset) || !std::isfinite(rewritten_yaw))
        {
            clear_cached_yaws();
            original(self, new_rotation, delta_seconds);
            return;
        }

        if (apply_facing_offset)
        {
            rewritten_rotation.SetYaw(rewritten_yaw);
            g_face_rotation_rewrite_count.fetch_add(1, std::memory_order_relaxed);
        }

        cache_yaws(input_yaw, rewritten_yaw);
        original(self, rewritten_rotation, delta_seconds);
    }

    void hooked_pawn_add_movement_input(void* self, const RC::Unreal::FVector& world_direction, float scale_value, bool b_force)
    {
        NativeHookCallGuard hook_call{};
        if (!hook_call.uses_trampoline())
        {
            hook_call.wait_until_detached();
            const auto target = g_pawn_add_movement_input_target.load(std::memory_order_acquire);
            if (target != 0)
            {
                std::bit_cast<AddMovementInputFn>(target)(self, world_direction, scale_value, b_force);
            }
            return;
        }

        const auto self_address = reinterpret_cast<std::uint64_t>(self);
        const auto expected_local_pawn_address = g_expected_local_pawn_address.load(std::memory_order_acquire);
        const auto original = std::bit_cast<AddMovementInputFn>(g_pawn_add_movement_input_trampoline);
        if (expected_local_pawn_address == 0 || self_address != expected_local_pawn_address)
        {
            original(self, world_direction, scale_value, b_force);
            return;
        }

        g_local_pawn_add_movement_input_hit_count.fetch_add(1, std::memory_order_relaxed);
        auto rewritten_direction = world_direction;
        const auto finite_scale_value = std::isfinite(static_cast<double>(scale_value));
        const auto finite_direction = std::isfinite(world_direction.X()) && std::isfinite(world_direction.Y()) && std::isfinite(world_direction.Z());
        const auto should_attempt_rewrite = finite_scale_value && finite_direction && std::abs(static_cast<double>(scale_value)) > kMovementRewriteDeadZone;
        const auto rewrote_direction = should_attempt_rewrite && rebase_actor_relative_direction_to_control_yaw(world_direction, rewritten_direction);

        if (rewrote_direction)
        {
            g_camera_relative_movement_rewrite_count.fetch_add(1, std::memory_order_relaxed);
        }

        original(self, rewritten_direction, scale_value, b_force);
    }
} // namespace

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

        auto install_detour(DetourSlot& slot,
                            const wchar_t* log_prefix,
                            const wchar_t* label,
                            std::uint64_t target_address,
                            std::uint64_t hook_address,
                            std::uint64_t* trampoline_storage) -> bool;
        auto unhook_detour(DetourSlot& slot) -> bool;
        auto shutdown() -> void;
    };

    NativeDetours::NativeDetours() : m_impl(std::make_unique<Impl>())
    {
        g_native_write_third_person_enabled.store(false, std::memory_order_release);
        g_camera_relative_movement_enabled.store(false, std::memory_order_release);
        g_expected_local_pawn_address.store(0, std::memory_order_release);
        g_expected_local_movement_address.store(0, std::memory_order_release);
        clear_cached_yaws();
        reset_native_hook_stats();
        g_trampoline_admission.store(0, std::memory_order_release);
        g_native_hook_lifecycle.store(NativeHookLifecycle::Running, std::memory_order_release);
    }

    NativeDetours::~NativeDetours()
    {
        g_native_write_third_person_enabled.store(false, std::memory_order_release);
        g_camera_relative_movement_enabled.store(false, std::memory_order_release);
        g_expected_local_pawn_address.store(0, std::memory_order_release);
        g_expected_local_movement_address.store(0, std::memory_order_release);
        clear_cached_yaws();
        report_and_reset_native_hook_stats(STR("shutdown"));

        if (m_impl)
        {
            m_impl->shutdown();
        }
    }

    auto NativeDetours::install_facing_detour() -> void
    {
        const auto target = resolve_abiotic_character_face_rotation_address();
        if (target == 0)
        {
            Output::send<RC::LogLevel::Warning>(STR("[AbioticThirdPersonCpp] [FACING] install skipped: AAbioticCharacter::FaceRotation address unresolved.\n"));
            return;
        }

        if (!m_impl->facing_detour.installed && !matches_code_signature(target, kAbioticCharacterFaceRotationSignature))
        {
            Output::send<RC::LogLevel::Warning>(
                    STR("[AbioticThirdPersonCpp] [FACING] install skipped: signature mismatch for Steam build 24195390 target=0x{:016X}.\n"),
                    target);
            return;
        }

        g_abiotic_face_rotation_target.store(target, std::memory_order_release);
        m_impl->install_detour(m_impl->facing_detour,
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
            Output::send<RC::LogLevel::Warning>(STR("[AbioticThirdPersonCpp] [DECOUPLE] install skipped: APawn::AddMovementInput address unresolved.\n"));
            return;
        }

        if (!m_impl->pawn_add_movement_input_detour.installed && !matches_code_signature(target, kPawnAddMovementInputSignature))
        {
            Output::send<RC::LogLevel::Warning>(
                    STR("[AbioticThirdPersonCpp] [DECOUPLE] install skipped: signature mismatch for Steam build 24195390 target=0x{:016X}.\n"),
                    target);
            return;
        }

        g_pawn_add_movement_input_target.store(target, std::memory_order_release);
        m_impl->install_detour(m_impl->pawn_add_movement_input_detour,
                               STR("[DECOUPLE]"),
                               STR("APawn::AddMovementInput"),
                               target,
                               std::bit_cast<std::uint64_t>(&hooked_pawn_add_movement_input),
                               &g_pawn_add_movement_input_trampoline);
    }

    auto NativeDetours::set_local_context(std::uint64_t local_pawn_address, std::uint64_t local_movement_address) -> void
    {
        g_expected_local_pawn_address.store(0, std::memory_order_release);
        g_expected_local_movement_address.store(0, std::memory_order_release);
        clear_cached_yaws();
        reset_native_hook_stats();
        g_expected_local_movement_address.store(local_movement_address, std::memory_order_release);
        g_expected_local_pawn_address.store(local_pawn_address, std::memory_order_release);

        const auto local_pawn_text = local_pawn_address != 0 ? std::format(L"0x{:016X}", local_pawn_address) : std::wstring(L"null");
        const auto local_movement_text = local_movement_address != 0 ? std::format(L"0x{:016X}", local_movement_address) : std::wstring(L"null");

        Output::send<RC::LogLevel::Warning>(STR("[AbioticThirdPersonCpp] [DECOUPLE] context localPawn={} localMovement={}\n"), local_pawn_text, local_movement_text);
    }

    auto NativeDetours::set_third_person_enabled(bool enabled) -> void
    {
        const auto previous = g_native_write_third_person_enabled.exchange(enabled, std::memory_order_acq_rel);

        if (!enabled)
        {
            g_camera_relative_movement_enabled.store(false, std::memory_order_release);
            g_expected_local_pawn_address.store(0, std::memory_order_release);
            g_expected_local_movement_address.store(0, std::memory_order_release);
            clear_cached_yaws();

            if (previous)
            {
                report_and_reset_native_hook_stats(STR("third-person disabled"));
            }
        }

        if (previous == enabled)
        {
            return;
        }

        Output::send<RC::LogLevel::Warning>(STR("[AbioticThirdPersonCpp] [DECOUPLE] third-person gate -> {}\n"), enabled ? STR("enabled") : STR("disabled"));
    }

    auto NativeDetours::set_camera_relative_movement_enabled(bool enabled) -> void
    {
        const auto previous = g_camera_relative_movement_enabled.exchange(enabled, std::memory_order_acq_rel);

        if (!enabled)
        {
            clear_cached_yaws();
        }

        if (previous == enabled)
        {
            return;
        }

        Output::send<RC::LogLevel::Warning>(STR("[AbioticThirdPersonCpp] [DECOUPLE] movement compensation -> {} thirdPersonGate={}\n"),
                                            enabled ? STR("enabled") : STR("disabled"),
                                            g_native_write_third_person_enabled.load() ? STR("true") : STR("false"));
    }

    auto NativeDetours::set_movement_rewrite_yaw_offset(double yaw_offset_degrees) -> void
    {
        const auto sanitized_yaw_offset = std::isfinite(yaw_offset_degrees) ? yaw_offset_degrees : 0.0;
        const auto previous = g_movement_rewrite_yaw_offset_degrees.exchange(sanitized_yaw_offset, std::memory_order_acq_rel);

        Output::send<RC::LogLevel::Warning>(
                STR("[AbioticThirdPersonCpp] [DECOUPLE] movement rewrite yaw offset -> {:.2f} previous={:.2f} thirdPersonGate={} movementGate={}\n"),
                sanitized_yaw_offset,
                previous,
                g_native_write_third_person_enabled.load() ? STR("true") : STR("false"),
                g_camera_relative_movement_enabled.load() ? STR("true") : STR("false"));
    }

    auto NativeDetours::set_face_rotation_yaw_offset(double yaw_offset_degrees) -> void
    {
        const auto sanitized_yaw_offset = std::isfinite(yaw_offset_degrees) ? yaw_offset_degrees : 0.0;
        const auto previous = g_face_rotation_yaw_offset_degrees.exchange(sanitized_yaw_offset, std::memory_order_acq_rel);
        const auto enabled = std::abs(sanitized_yaw_offset) > 0.01;
        const auto previous_enabled = g_face_rotation_yaw_offset_enabled.exchange(enabled, std::memory_order_acq_rel);

        Output::send<RC::LogLevel::Warning>(
                STR("[AbioticThirdPersonCpp] [FACING] yaw offset -> {:.2f} previous={:.2f} enabled={} previousEnabled={} thirdPersonGate={} movementGate={}\n"),
                sanitized_yaw_offset,
                previous,
                enabled ? STR("true") : STR("false"),
                previous_enabled ? STR("true") : STR("false"),
                g_native_write_third_person_enabled.load() ? STR("true") : STR("false"),
                g_camera_relative_movement_enabled.load() ? STR("true") : STR("false"));
    }

    auto NativeDetours::Impl::install_detour(DetourSlot& slot,
                                             const wchar_t* log_prefix,
                                             const wchar_t* label,
                                             std::uint64_t target_address,
                                             std::uint64_t hook_address,
                                             std::uint64_t* trampoline_storage) -> bool
    {
        if (slot.installed)
        {
            Output::send<RC::LogLevel::Warning>(STR("[AbioticThirdPersonCpp] {} skipped: already installed label={} target=0x{:016X}\n"),
                                                log_prefix,
                                                slot.installed_label,
                                                slot.target_address);
            return false;
        }

        if (target_address == 0 || hook_address == 0 || !trampoline_storage)
        {
            Output::send<RC::LogLevel::Warning>(STR("[AbioticThirdPersonCpp] {} skipped: invalid address label={} target=0x{:016X} hook=0x{:016X}\n"),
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

        Output::send<RC::LogLevel::Warning>(STR("[AbioticThirdPersonCpp] {} install label={} hooked={} target=0x{:016X} hook=0x{:016X} trampoline=0x{:016X}\n"),
                                            log_prefix,
                                            label,
                                            hooked ? STR("true") : STR("false"),
                                            target_address,
                                            hook_address,
                                            slot.trampoline_address);

        return hooked;
    }

    auto NativeDetours::Impl::unhook_detour(DetourSlot& slot) -> bool
    {
        if (!slot.detour || !slot.installed)
        {
            return true;
        }

        const auto unhooked = slot.detour->unHook();
        if (unhooked)
        {
            slot.installed = false;
        }

        return unhooked;
    }

    auto NativeDetours::Impl::shutdown() -> void
    {
        g_native_hook_lifecycle.store(NativeHookLifecycle::Draining, std::memory_order_release);
        g_trampoline_admission.fetch_or(kTrampolineAdmissionClosed, std::memory_order_acq_rel);

        constexpr unsigned kMaximumDrainPolls = 2000;
        auto trampoline_drain_polls = 0U;
        while ((g_trampoline_admission.load(std::memory_order_acquire) & kTrampolineAdmissionCountMask) != 0 && trampoline_drain_polls < kMaximumDrainPolls)
        {
            ++trampoline_drain_polls;
            ::Sleep(1);
        }

        const auto active_trampoline_calls = g_trampoline_admission.load(std::memory_order_acquire) & kTrampolineAdmissionCountMask;
        const auto movement_unhooked = unhook_detour(pawn_add_movement_input_detour);
        const auto facing_unhooked = unhook_detour(facing_detour);
        g_native_hook_lifecycle.store(NativeHookLifecycle::Detached, std::memory_order_release);

        constexpr unsigned kRequiredQuietPolls = 4;
        auto quiet_polls = 0U;
        for (auto poll = 0U; poll < kMaximumDrainPolls && quiet_polls < kRequiredQuietPolls; ++poll)
        {
            if (g_active_native_hook_calls.load(std::memory_order_acquire) == 0)
            {
                ++quiet_polls;
            }
            else
            {
                quiet_polls = 0;
            }

            if (quiet_polls < kRequiredQuietPolls)
            {
                ::Sleep(1);
            }
        }

        const auto active_calls = g_active_native_hook_calls.load(std::memory_order_acquire);
        const auto drained = active_calls == 0 && quiet_polls == kRequiredQuietPolls;
        Output::send<RC::LogLevel::Warning>(STR("[AbioticThirdPersonCpp] [STABILITY] native hook shutdown trampolineDrained={} "
                                                "movementRestored={} facingRestored={} bodyDrained={} activeTrampolineCalls={} activeBodyCalls={}\n"),
                                            active_trampoline_calls == 0 ? STR("true") : STR("false"),
                                            movement_unhooked ? STR("true") : STR("false"),
                                            facing_unhooked ? STR("true") : STR("false"),
                                            drained ? STR("true") : STR("false"),
                                            active_trampoline_calls,
                                            active_calls);

        pawn_add_movement_input_detour.detour.reset();
        facing_detour.detour.reset();
    }
} // namespace RC::AbioticThirdPersonCpp
