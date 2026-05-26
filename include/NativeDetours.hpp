#pragma once

#include <cstdint>
#include <memory>
#include <string>

namespace RC::AbioticThirdPersonCpp
{
    class NativeDetours
    {
      public:
        NativeDetours();
        ~NativeDetours();

        NativeDetours(const NativeDetours&) = delete;
        auto operator=(const NativeDetours&) -> NativeDetours& = delete;

        auto install_facing_detour() -> void;
        auto install_camera_relative_movement_detour() -> void;
        auto set_local_context(std::uint64_t local_pawn_address, std::uint64_t local_movement_address) -> void;
        auto set_third_person_enabled(bool enabled) -> void;
        auto set_camera_relative_movement_enabled(bool enabled) -> void;
        auto set_movement_rewrite_yaw_offset(double yaw_offset_degrees) -> void;
        auto set_face_rotation_yaw_offset(double yaw_offset_degrees) -> void;

      private:
        struct Impl;
        std::unique_ptr<Impl> m_impl;
    };
} // namespace RC::AbioticThirdPersonCpp
