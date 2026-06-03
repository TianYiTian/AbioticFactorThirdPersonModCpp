#include <AbioticThirdPersonCpp.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <format>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <DynamicOutput/Output.hpp>
#include <Helpers/String.hpp>
#include <Input/Handler.hpp>
#include <Input/KeyDef.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/Core/Windows/WindowsHWrapper.hpp>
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

    struct HotkeyBinding
    {
        RC::Input::Key key{};
        RC::Input::Handler::ModifierKeyArray modifiers{};
        bool has_modifiers{false};
        std::string display{};
    };

    struct HotkeyParseResult
    {
        bool success{false};
        HotkeyBinding binding{};
        std::string error{};
    };

    struct CameraConfigValues
    {
        std::optional<float> camera_distance{};
        std::optional<double> side_offset{};
        std::optional<double> camera_height{};
        std::optional<double> fixed_yaw_offset{};
    };

    const std::array<std::pair<std::string_view, std::string_view>, 14> kDefaultHotkeys{{
        {"ToggleThirdPerson", "F9"},
        {"FullReset", "Ctrl+Alt+F9"},
        {"FixedYawIncrease", "Ctrl+F5"},
        {"FixedYawDecrease", "Alt+F5"},
        {"FixedYawReset", "Ctrl+Alt+F5"},
        {"CameraDistanceIncrease", "Ctrl+F6"},
        {"CameraDistanceDecrease", "Alt+F6"},
        {"CameraDistanceReset", "Ctrl+Alt+F6"},
        {"CameraSideIncrease", "Ctrl+F7"},
        {"CameraSideDecrease", "Alt+F7"},
        {"CameraSideReset", "Ctrl+Alt+F7"},
        {"CameraHeightIncrease", "Ctrl+F8"},
        {"CameraHeightDecrease", "Alt+F8"},
        {"CameraHeightReset", "Ctrl+Alt+F8"},
    }};

    constexpr std::string_view kDefaultConfigText = R"(# AbioticThirdPersonCpp hotkey config
# Edit values on the right side, then restart the game.
# Supported modifiers: Ctrl, Control, Alt, Shift
# Examples: F9, Ctrl+F6, Ctrl+Alt+F8
# Recommended safe numpad keys: Num_Zero through Num_Five.
# Reserved by UE4SS built-ins and rejected: Ctrl+R, Ctrl+O, Ctrl+J, Ctrl+H,
# Ctrl+Y, Ctrl+Num_Six/Seven/Eight/Nine, F10, Tilde/OEM_Three.

[Hotkeys]
ToggleThirdPerson = F9
FullReset = Ctrl+Alt+F9

FixedYawIncrease = Ctrl+F5
FixedYawDecrease = Alt+F5
FixedYawReset = Ctrl+Alt+F5

CameraDistanceIncrease = Ctrl+F6
CameraDistanceDecrease = Alt+F6
CameraDistanceReset = Ctrl+Alt+F6

CameraSideIncrease = Ctrl+F7
CameraSideDecrease = Alt+F7
CameraSideReset = Ctrl+Alt+F7

CameraHeightIncrease = Ctrl+F8
CameraHeightDecrease = Alt+F8
CameraHeightReset = Ctrl+Alt+F8

[Camera]
CameraDistance = 100
SideOffset = 30
CameraHeight = 40
FixedYawOffset = 0
)";

    auto trim(std::string_view input) -> std::string
    {
        auto begin = input.begin();
        auto end = input.end();
        while (begin != end && std::isspace(static_cast<unsigned char>(*begin)))
        {
            ++begin;
        }

        while (begin != end && std::isspace(static_cast<unsigned char>(*(end - 1))))
        {
            --end;
        }

        return std::string{begin, end};
    }

    auto to_lower_ascii(std::string_view input) -> std::string
    {
        std::string result{input};
        std::ranges::transform(result, result.begin(), [](unsigned char value) {
            return static_cast<char>(std::tolower(value));
        });
        return result;
    }

    auto normalize_config_key(std::string_view input) -> std::string
    {
        auto result = to_lower_ascii(trim(input));
        std::erase_if(result, [](char value) {
            return value == '_' || value == '-' || std::isspace(static_cast<unsigned char>(value));
        });
        return result;
    }

    auto parse_ini_section_name(std::string_view stripped) -> std::optional<std::string>
    {
        if (stripped.size() < 2 || stripped.front() != '[' || stripped.back() != ']')
        {
            return std::nullopt;
        }

        return to_lower_ascii(trim(stripped.substr(1, stripped.size() - 2)));
    }

    auto strip_utf8_bom_if_present(std::string& line, int line_number) -> void
    {
        if (line_number == 1 && line.size() >= 3 &&
            static_cast<unsigned char>(line[0]) == 0xEF &&
            static_cast<unsigned char>(line[1]) == 0xBB &&
            static_cast<unsigned char>(line[2]) == 0xBF)
        {
            line.erase(0, 3);
        }
    }

    auto parse_config_number(std::string_view value) -> std::optional<double>
    {
        const auto text = trim(value);
        if (text.empty())
        {
            return std::nullopt;
        }

        try
        {
            std::size_t parsed_length = 0;
            const auto parsed = std::stod(text, &parsed_length);
            if (!std::isfinite(parsed))
            {
                return std::nullopt;
            }

            if (!trim(std::string_view{text}.substr(parsed_length)).empty())
            {
                return std::nullopt;
            }

            return parsed;
        }
        catch (...)
        {
            return std::nullopt;
        }
    }

    auto format_config_number(double value) -> std::string
    {
        auto text = std::format("{:.2f}", value);
        while (text.size() > 1 && text.back() == '0')
        {
            text.pop_back();
        }
        if (!text.empty() && text.back() == '.')
        {
            text.pop_back();
        }
        if (text == "-0")
        {
            return "0";
        }
        return text;
    }

    auto to_upper_ascii(std::string_view input) -> std::string
    {
        std::string result{input};
        std::ranges::transform(result, result.begin(), [](unsigned char value) {
            return static_cast<char>(std::toupper(value));
        });
        return result;
    }

    auto split_hotkey_chord(std::string_view chord) -> std::vector<std::string>
    {
        std::vector<std::string> tokens{};
        std::string current{};
        std::stringstream stream{std::string{chord}};
        while (std::getline(stream, current, '+'))
        {
            auto token = trim(current);
            if (!token.empty())
            {
                tokens.emplace_back(std::move(token));
            }
        }
        return tokens;
    }

    auto parse_function_key(std::string_view lower_key_name, RC::Input::Key& key) -> bool
    {
        if (lower_key_name.size() < 2 || lower_key_name.front() != 'f')
        {
            return false;
        }

        auto index = 0;
        for (const auto value : lower_key_name.substr(1))
        {
            if (!std::isdigit(static_cast<unsigned char>(value)))
            {
                return false;
            }
            index = (index * 10) + (value - '0');
        }

        if (index < 1 || index > 24)
        {
            return false;
        }

        key = static_cast<RC::Input::Key>(static_cast<int>(RC::Input::Key::F1) + index - 1);
        return true;
    }

    auto parse_hotkey_key_name(std::string_view key_name, RC::Input::Key& key) -> bool
    {
        const auto lower = to_lower_ascii(key_name);
        if (lower.size() == 1)
        {
            const auto value = static_cast<unsigned char>(lower.front());
            if (value >= 'a' && value <= 'z')
            {
                key = static_cast<RC::Input::Key>(std::toupper(value));
                return true;
            }
            if (value >= '0' && value <= '9')
            {
                key = static_cast<RC::Input::Key>(value);
                return true;
            }
        }

        if (parse_function_key(lower, key))
        {
            return true;
        }

        static const std::unordered_map<std::string_view, RC::Input::Key> kNamedKeys{
            {"zero", RC::Input::Key::ZERO},
            {"one", RC::Input::Key::ONE},
            {"two", RC::Input::Key::TWO},
            {"three", RC::Input::Key::THREE},
            {"four", RC::Input::Key::FOUR},
            {"five", RC::Input::Key::FIVE},
            {"six", RC::Input::Key::SIX},
            {"seven", RC::Input::Key::SEVEN},
            {"eight", RC::Input::Key::EIGHT},
            {"nine", RC::Input::Key::NINE},
            {"num_zero", RC::Input::Key::NUM_ZERO},
            {"num_one", RC::Input::Key::NUM_ONE},
            {"num_two", RC::Input::Key::NUM_TWO},
            {"num_three", RC::Input::Key::NUM_THREE},
            {"num_four", RC::Input::Key::NUM_FOUR},
            {"num_five", RC::Input::Key::NUM_FIVE},
            {"num_six", RC::Input::Key::NUM_SIX},
            {"num_seven", RC::Input::Key::NUM_SEVEN},
            {"num_eight", RC::Input::Key::NUM_EIGHT},
            {"num_nine", RC::Input::Key::NUM_NINE},
            {"numpad0", RC::Input::Key::NUM_ZERO},
            {"numpad1", RC::Input::Key::NUM_ONE},
            {"numpad2", RC::Input::Key::NUM_TWO},
            {"numpad3", RC::Input::Key::NUM_THREE},
            {"numpad4", RC::Input::Key::NUM_FOUR},
            {"numpad5", RC::Input::Key::NUM_FIVE},
            {"numpad6", RC::Input::Key::NUM_SIX},
            {"numpad7", RC::Input::Key::NUM_SEVEN},
            {"numpad8", RC::Input::Key::NUM_EIGHT},
            {"numpad9", RC::Input::Key::NUM_NINE},
            {"escape", RC::Input::Key::ESCAPE},
            {"esc", RC::Input::Key::ESCAPE},
            {"space", RC::Input::Key::SPACE},
            {"tab", RC::Input::Key::TAB},
            {"return", RC::Input::Key::RETURN},
            {"enter", RC::Input::Key::RETURN},
            {"backspace", RC::Input::Key::BACKSPACE},
            {"page_up", RC::Input::Key::PAGE_UP},
            {"page_down", RC::Input::Key::PAGE_DOWN},
            {"home", RC::Input::Key::HOME},
            {"end", RC::Input::Key::END},
            {"left_arrow", RC::Input::Key::LEFT_ARROW},
            {"up_arrow", RC::Input::Key::UP_ARROW},
            {"right_arrow", RC::Input::Key::RIGHT_ARROW},
            {"down_arrow", RC::Input::Key::DOWN_ARROW},
            {"ins", RC::Input::Key::INS},
            {"insert", RC::Input::Key::INS},
            {"del", RC::Input::Key::DEL},
            {"delete", RC::Input::Key::DEL},
            {"num_lock", RC::Input::Key::NUM_LOCK},
            {"scroll_lock", RC::Input::Key::SCROLL_LOCK},
            {"oem_three", RC::Input::Key::OEM_THREE},
            {"tilde", RC::Input::Key::OEM_THREE},
            {"grave", RC::Input::Key::OEM_THREE},
            {"backtick", RC::Input::Key::OEM_THREE},
            {"multiply", RC::Input::Key::MULTIPLY},
            {"add", RC::Input::Key::ADD},
            {"subtract", RC::Input::Key::SUBTRACT},
            {"decimal", RC::Input::Key::DECIMAL},
            {"divide", RC::Input::Key::DIVIDE},
        };

        if (const auto found = kNamedKeys.find(lower); found != kNamedKeys.end())
        {
            key = found->second;
            return true;
        }

        return false;
    }

    auto get_this_module_path() -> std::filesystem::path
    {
        HMODULE module{};
        const auto flags = GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT;
        if (!::GetModuleHandleExW(flags, reinterpret_cast<LPCWSTR>(&get_this_module_path), &module) || !module)
        {
            return {};
        }

        std::wstring buffer(32768, L'\0');
        const auto length = ::GetModuleFileNameW(module, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (length == 0 || length >= buffer.size())
        {
            return {};
        }

        buffer.resize(length);
        return std::filesystem::path{buffer};
    }

    auto get_config_path() -> std::filesystem::path
    {
        const auto module_path = get_this_module_path();
        if (module_path.empty())
        {
            return std::filesystem::path{"config.ini"};
        }

        const auto dlls_directory = module_path.parent_path();
        const auto directory_name = to_lower_ascii(dlls_directory.filename().string());
        const auto mod_directory = directory_name == "dlls" ? dlls_directory.parent_path() : dlls_directory;
        return mod_directory / "config.ini";
    }

    auto write_default_config_if_missing(const std::filesystem::path& config_path) -> void
    {
        std::error_code error{};
        if (std::filesystem::exists(config_path, error))
        {
            return;
        }

        if (!config_path.parent_path().empty())
        {
            std::filesystem::create_directories(config_path.parent_path(), error);
        }
        std::ofstream file{config_path, std::ios::binary};
        if (!file)
        {
            Output::send<LogLevel::Warning>(
                STR("[AbioticThirdPersonCpp] [HOTKEY-CONFIG] failed to create default config at {}\n"),
                config_path.wstring());
            return;
        }

        file << kDefaultConfigText;
        Output::send<LogLevel::Warning>(
            STR("[AbioticThirdPersonCpp] [HOTKEY-CONFIG] wrote default config to {}\n"),
            config_path.wstring());
    }

    auto read_hotkey_config() -> std::unordered_map<std::string, std::string>
    {
        std::unordered_map<std::string, std::string> values{};
        const auto config_path = get_config_path();
        write_default_config_if_missing(config_path);

        std::ifstream file{config_path, std::ios::binary};
        if (!file)
        {
            Output::send<LogLevel::Warning>(
                STR("[AbioticThirdPersonCpp] [HOTKEY-CONFIG] failed to read config at {}; using defaults.\n"),
                config_path.wstring());
            return values;
        }

        auto in_hotkeys_section = false;
        std::string line{};
        auto line_number = 0;
        while (std::getline(file, line))
        {
            ++line_number;
            if (line_number == 1 && line.size() >= 3 &&
                static_cast<unsigned char>(line[0]) == 0xEF &&
                static_cast<unsigned char>(line[1]) == 0xBB &&
                static_cast<unsigned char>(line[2]) == 0xBF)
            {
                line.erase(0, 3);
            }

            auto stripped = trim(line);
            if (stripped.empty() || stripped[0] == '#' || stripped[0] == ';')
            {
                continue;
            }

            if (stripped.front() == '[' && stripped.back() == ']')
            {
                const auto section_name = to_lower_ascii(trim(std::string_view{stripped}.substr(1, stripped.size() - 2)));
                in_hotkeys_section = section_name == "hotkeys";
                continue;
            }

            if (!in_hotkeys_section)
            {
                continue;
            }

            const auto equals = stripped.find('=');
            if (equals == std::string::npos)
            {
                Output::send<LogLevel::Warning>(
                    STR("[AbioticThirdPersonCpp] [HOTKEY-CONFIG] ignored malformed line {}: {}\n"),
                    line_number,
                    RC::to_wstring(stripped));
                continue;
            }

            auto name = trim(std::string_view{stripped}.substr(0, equals));
            auto value = trim(std::string_view{stripped}.substr(equals + 1));
            if (!name.empty() && !value.empty())
            {
                values[name] = value;
            }
        }

        Output::send<LogLevel::Warning>(
            STR("[AbioticThirdPersonCpp] [HOTKEY-CONFIG] loaded {} value(s) from {}\n"),
            values.size(),
            config_path.wstring());
        return values;
    }

    auto read_camera_config() -> CameraConfigValues
    {
        CameraConfigValues values{};
        const auto config_path = get_config_path();
        write_default_config_if_missing(config_path);

        std::ifstream file{config_path, std::ios::binary};
        if (!file)
        {
            Output::send<LogLevel::Warning>(
                STR("[AbioticThirdPersonCpp] [CAMERA-CONFIG] failed to read config at {}; using defaults.\n"),
                config_path.wstring());
            return values;
        }

        auto in_camera_section = false;
        std::string line{};
        auto line_number = 0;
        while (std::getline(file, line))
        {
            ++line_number;
            strip_utf8_bom_if_present(line, line_number);

            auto stripped = trim(line);
            if (stripped.empty() || stripped[0] == '#' || stripped[0] == ';')
            {
                continue;
            }

            if (const auto section_name = parse_ini_section_name(stripped))
            {
                in_camera_section = *section_name == "camera";
                continue;
            }

            if (!in_camera_section)
            {
                continue;
            }

            const auto equals = stripped.find('=');
            if (equals == std::string::npos)
            {
                Output::send<LogLevel::Warning>(
                    STR("[AbioticThirdPersonCpp] [CAMERA-CONFIG] ignored malformed line {}: {}\n"),
                    line_number,
                    RC::to_wstring(stripped));
                continue;
            }

            const auto name = normalize_config_key(std::string_view{stripped}.substr(0, equals));
            const auto raw_value = trim(std::string_view{stripped}.substr(equals + 1));
            const auto parsed = parse_config_number(raw_value);
            if (!parsed)
            {
                Output::send<LogLevel::Warning>(
                    STR("[AbioticThirdPersonCpp] [CAMERA-CONFIG] ignored invalid {}='{}' on line {}.\n"),
                    RC::to_wstring(name),
                    RC::to_wstring(raw_value),
                    line_number);
                continue;
            }

            if (name == "cameradistance" || name == "targetarmlength" || name == "distance")
            {
                values.camera_distance = static_cast<float>(*parsed < kMinTargetArmLength ? kMinTargetArmLength : *parsed);
            }
            else if (name == "sideoffset" || name == "cameraside" || name == "camerarelativey")
            {
                values.side_offset = *parsed;
            }
            else if (name == "cameraheight" || name == "height" || name == "camerarelativez")
            {
                values.camera_height = *parsed;
            }
            else if (name == "fixedyawoffset" || name == "fixedyaw" || name == "yawoffset")
            {
                values.fixed_yaw_offset = *parsed;
            }
        }

        Output::send<LogLevel::Warning>(
            STR("[AbioticThirdPersonCpp] [CAMERA-CONFIG] loaded cameraDistance={} sideOffset={} cameraHeight={} fixedYawOffset={} from {}\n"),
            values.camera_distance ? STR("true") : STR("false"),
            values.side_offset ? STR("true") : STR("false"),
            values.camera_height ? STR("true") : STR("false"),
            values.fixed_yaw_offset ? STR("true") : STR("false"),
            config_path.wstring());
        return values;
    }

    auto desired_camera_config_entries(
        float camera_distance,
        double side_offset,
        double camera_height,
        double fixed_yaw_offset) -> std::array<std::pair<std::string, std::string>, 4>
    {
        return {{
            {"CameraDistance", format_config_number(camera_distance)},
            {"SideOffset", format_config_number(side_offset)},
            {"CameraHeight", format_config_number(camera_height)},
            {"FixedYawOffset", format_config_number(fixed_yaw_offset)},
        }};
    }

    auto write_camera_config(
        float camera_distance,
        double side_offset,
        double camera_height,
        double fixed_yaw_offset,
        const std::wstring& action_label) -> void
    {
        const auto config_path = get_config_path();
        write_default_config_if_missing(config_path);

        std::vector<std::string> lines{};
        {
            std::ifstream file{config_path, std::ios::binary};
            std::string line{};
            while (std::getline(file, line))
            {
                if (!line.empty() && line.back() == '\r')
                {
                    line.pop_back();
                }
                lines.emplace_back(std::move(line));
            }
        }

        const auto desired_entries = desired_camera_config_entries(
            camera_distance,
            side_offset,
            camera_height,
            fixed_yaw_offset);

        auto camera_section_start = lines.size();
        auto camera_section_end = lines.size();
        auto found_camera_section = false;

        for (auto index = 0U; index < lines.size(); ++index)
        {
            const auto stripped = trim(lines[index]);
            if (const auto section_name = parse_ini_section_name(stripped))
            {
                if (found_camera_section)
                {
                    camera_section_end = index;
                    break;
                }

                if (*section_name == "camera")
                {
                    found_camera_section = true;
                    camera_section_start = index;
                    camera_section_end = lines.size();
                }
            }
        }

        if (!found_camera_section)
        {
            if (!lines.empty() && !trim(lines.back()).empty())
            {
                lines.emplace_back("");
            }
            lines.emplace_back("[Camera]");
            for (const auto& [name, value] : desired_entries)
            {
                lines.emplace_back(std::format("{} = {}", name, value));
            }
        }
        else
        {
            std::unordered_set<std::string> seen_keys{};
            for (auto index = camera_section_start + 1; index < camera_section_end; ++index)
            {
                const auto stripped = trim(lines[index]);
                if (stripped.empty() || stripped[0] == '#' || stripped[0] == ';')
                {
                    continue;
                }

                const auto equals = stripped.find('=');
                if (equals == std::string::npos)
                {
                    continue;
                }

                const auto normalized_name = normalize_config_key(std::string_view{stripped}.substr(0, equals));
                for (const auto& [name, value] : desired_entries)
                {
                    if (normalized_name == normalize_config_key(name))
                    {
                        lines[index] = std::format("{} = {}", name, value);
                        seen_keys.insert(name);
                        break;
                    }
                }
            }

            std::vector<std::string> missing_lines{};
            for (const auto& [name, value] : desired_entries)
            {
                if (!seen_keys.contains(name))
                {
                    missing_lines.emplace_back(std::format("{} = {}", name, value));
                }
            }

            lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(camera_section_end), missing_lines.begin(), missing_lines.end());
        }

        std::ofstream file{config_path, std::ios::binary | std::ios::trunc};
        if (!file)
        {
            Output::send<LogLevel::Warning>(
                STR("[AbioticThirdPersonCpp] [CAMERA-CONFIG] failed to save config at {}\n"),
                config_path.wstring());
            return;
        }

        for (const auto& line : lines)
        {
            file << line << '\n';
        }

        Output::send<LogLevel::Warning>(
            STR("[AbioticThirdPersonCpp] [CAMERA-CONFIG] saved by {} -> distance={} side={} height={} fixedYaw={} at {}\n"),
            action_label,
            RC::to_wstring(format_config_number(camera_distance)),
            RC::to_wstring(format_config_number(side_offset)),
            RC::to_wstring(format_config_number(camera_height)),
            RC::to_wstring(format_config_number(fixed_yaw_offset)),
            config_path.wstring());
    }

    auto parse_hotkey_chord(std::string_view chord) -> HotkeyParseResult
    {
        auto tokens = split_hotkey_chord(chord);
        if (tokens.empty())
        {
            return {false, {}, "empty hotkey"};
        }

        HotkeyBinding binding{};
        auto modifier_count = 0U;
        auto has_ctrl = false;
        auto has_alt = false;
        auto has_shift = false;
        std::optional<std::string> key_token{};

        auto add_modifier = [&](RC::Input::ModifierKey key, bool& already_present) -> bool {
            if (already_present)
            {
                return true;
            }

            if (modifier_count >= binding.modifiers.size())
            {
                return false;
            }

            binding.modifiers[modifier_count++] = key;
            already_present = true;
            binding.has_modifiers = true;
            return true;
        };

        for (const auto& token : tokens)
        {
            const auto lower = to_lower_ascii(token);
            if (lower == "ctrl" || lower == "control")
            {
                if (!add_modifier(RC::Input::ModifierKey::CONTROL, has_ctrl))
                {
                    return {false, {}, "too many modifiers"};
                }
            }
            else if (lower == "alt")
            {
                if (!add_modifier(RC::Input::ModifierKey::ALT, has_alt))
                {
                    return {false, {}, "too many modifiers"};
                }
            }
            else if (lower == "shift")
            {
                if (!add_modifier(RC::Input::ModifierKey::SHIFT, has_shift))
                {
                    return {false, {}, "too many modifiers"};
                }
            }
            else
            {
                if (key_token.has_value())
                {
                    return {false, {}, "multiple main keys"};
                }
                key_token = token;
            }
        }

        if (!key_token.has_value())
        {
            return {false, {}, "missing main key"};
        }

        if (!parse_hotkey_key_name(*key_token, binding.key))
        {
            return {false, {}, std::format("unknown key '{}'", *key_token)};
        }

        std::vector<std::string> display_parts{};
        if (has_ctrl)
        {
            display_parts.emplace_back("Ctrl");
        }
        if (has_alt)
        {
            display_parts.emplace_back("Alt");
        }
        if (has_shift)
        {
            display_parts.emplace_back("Shift");
        }
        display_parts.emplace_back(to_upper_ascii(*key_token));

        std::string display{};
        for (const auto& part : display_parts)
        {
            if (!display.empty())
            {
                display += "+";
            }
            display += part;
        }
        binding.display = display;

        return {true, binding, {}};
    }

    auto canonical_hotkey_id(const HotkeyBinding& binding) -> std::string
    {
        const auto modifier_bits = RC::Input::ModifierKeys(binding.modifiers).keys;
        return std::format("{}:{}", static_cast<unsigned>(binding.key), modifier_bits);
    }

    auto is_ue4ss_reserved_hotkey(const HotkeyBinding& binding) -> bool
    {
        if (binding.key == RC::Input::Key::F10 || binding.key == RC::Input::Key::OEM_THREE)
        {
            return true;
        }

        const auto modifiers = RC::Input::ModifierKeys(binding.modifiers);
        if (!(modifiers & RC::Input::ModifierKey::CONTROL))
        {
            return false;
        }

        switch (binding.key)
        {
        case RC::Input::Key::H:
        case RC::Input::Key::J:
        case RC::Input::Key::O:
        case RC::Input::Key::R:
        case RC::Input::Key::Y:
        case RC::Input::Key::NUM_SIX:
        case RC::Input::Key::NUM_SEVEN:
        case RC::Input::Key::NUM_EIGHT:
        case RC::Input::Key::NUM_NINE:
            return true;
        default:
            return false;
        }
    }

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
        ModVersion = STR("0.10.5");
        ModAuthors = STR("OpenAI");
        ModDescription = STR("UE4SS C++ third-person camera toggle with fixed yaw facing offset and movement compensation for Abiotic Factor.");
        m_native_detours.set_third_person_enabled(false);
        m_native_detours.set_camera_relative_movement_enabled(false);
        m_native_detours.set_movement_rewrite_yaw_offset(0.0);
        apply_current_facing_offset_preset();
    }

    auto AbioticThirdPersonCpp::on_unreal_init() -> void
    {
        load_camera_config();
        Output::send<LogLevel::Warning>(
            STR("[AbioticThirdPersonCpp] Unreal initialized. Release path: {}, facing={}, configurable hotkeys loaded from config.ini.\n"),
            format_camera_preset_state(),
            format_facing_preset_state());
        register_hotkeys();

        Hook::RegisterEngineTickPostCallback([this](UEngine*, float) {
            process_game_thread_work();
        });
        Hook::RegisterGameViewportClientTickPostCallback([this](UGameViewportClient*, float) {
            process_game_thread_work();
        });

        Output::send<LogLevel::Warning>(
            STR("[AbioticThirdPersonCpp] Registered EngineTick and GameViewportClientTick game-thread workers.\n"));
    }

    auto AbioticThirdPersonCpp::on_update() -> void
    {
        // UE object calls are unsafe here; EngineTick handles game-thread work.
    }

    auto AbioticThirdPersonCpp::load_camera_config() -> void
    {
        const auto values = read_camera_config();
        if (values.camera_distance)
        {
            m_camera_target_arm_length = *values.camera_distance;
        }
        if (values.side_offset)
        {
            m_camera_relative_y = *values.side_offset;
        }
        if (values.camera_height)
        {
            m_camera_relative_z = *values.camera_height;
        }
        if (values.fixed_yaw_offset)
        {
            m_fixed_yaw_offset = *values.fixed_yaw_offset;
            apply_current_facing_offset_preset();
        }

        Output::send<LogLevel::Warning>(
            STR("[AbioticThirdPersonCpp] [CAMERA-CONFIG] active values -> {} {}\n"),
            format_camera_preset_state(),
            format_facing_preset_state());
    }

    auto AbioticThirdPersonCpp::save_camera_config(const std::wstring& action_label) const -> void
    {
        write_camera_config(
            m_camera_target_arm_length,
            m_camera_relative_y,
            m_camera_relative_z,
            m_fixed_yaw_offset,
            action_label);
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
        const auto config_values = read_hotkey_config();
        std::unordered_set<std::string> registered_hotkeys{};

        auto default_for_action = [](std::string_view action_name) -> std::string_view {
            for (const auto& [name, chord] : kDefaultHotkeys)
            {
                if (name == action_name)
                {
                    return chord;
                }
            }
            return {};
        };

        auto register_configured_hotkey =
            [this, &config_values, &registered_hotkeys, &default_for_action](
                std::string_view action_name,
                const EventCallbackCallable& callback) {
                const auto default_chord = default_for_action(action_name);
                auto chord = std::string{default_chord};
                auto used_default = true;

                if (const auto configured = config_values.find(std::string{action_name}); configured != config_values.end())
                {
                    chord = configured->second;
                    used_default = false;
                }

                auto parsed = parse_hotkey_chord(chord);
                if (!parsed.success && !used_default)
                {
                    Output::send<LogLevel::Warning>(
                        STR("[AbioticThirdPersonCpp] [HOTKEY-CONFIG] invalid {}='{}' ({}); falling back to '{}'.\n"),
                        RC::to_wstring(action_name),
                        RC::to_wstring(chord),
                        RC::to_wstring(parsed.error),
                        RC::to_wstring(default_chord));
                    parsed = parse_hotkey_chord(default_chord);
                    used_default = true;
                }

                if (!parsed.success)
                {
                    Output::send<LogLevel::Warning>(
                        STR("[AbioticThirdPersonCpp] [HOTKEY-CONFIG] failed to register {}: {}\n"),
                        RC::to_wstring(action_name),
                        RC::to_wstring(parsed.error));
                    return;
                }

                if (is_ue4ss_reserved_hotkey(parsed.binding))
                {
                    if (!used_default)
                    {
                        Output::send<LogLevel::Warning>(
                            STR("[AbioticThirdPersonCpp] [HOTKEY-CONFIG] {} -> {} is reserved by UE4SS built-in hotkeys; falling back to '{}'.\n"),
                            RC::to_wstring(action_name),
                            RC::to_wstring(parsed.binding.display),
                            RC::to_wstring(default_chord));
                        parsed = parse_hotkey_chord(default_chord);
                        used_default = true;
                    }

                    if (!parsed.success || is_ue4ss_reserved_hotkey(parsed.binding))
                    {
                        Output::send<LogLevel::Warning>(
                            STR("[AbioticThirdPersonCpp] [HOTKEY-CONFIG] skipped {} because {} is reserved by UE4SS built-in hotkeys.\n"),
                            RC::to_wstring(action_name),
                            RC::to_wstring(parsed.binding.display));
                        return;
                    }
                }

                const auto canonical_id = canonical_hotkey_id(parsed.binding);
                if (registered_hotkeys.contains(canonical_id))
                {
                    Output::send<LogLevel::Warning>(
                        STR("[AbioticThirdPersonCpp] [HOTKEY-CONFIG] duplicate hotkey {} for {}; action not registered.\n"),
                        RC::to_wstring(parsed.binding.display),
                        RC::to_wstring(action_name));
                    return;
                }
                registered_hotkeys.insert(canonical_id);

                if (parsed.binding.has_modifiers)
                {
                    register_keydown_event(parsed.binding.key, parsed.binding.modifiers, callback);
                }
                else
                {
                    register_keydown_event(parsed.binding.key, callback);
                }

                Output::send<LogLevel::Warning>(
                    STR("[AbioticThirdPersonCpp] [HOTKEY-CONFIG] registered {} -> {}\n"),
                    RC::to_wstring(action_name),
                    RC::to_wstring(parsed.binding.display));
            };

        register_configured_hotkey("ToggleThirdPerson", [this]() {
            request_toggle();
        });

        register_configured_hotkey("FullReset", [this]() {
            request_camera_preset_reset();
        });

        register_configured_hotkey("CameraDistanceIncrease", [this]() {
            request_target_arm_length_adjust(1);
        });

        register_configured_hotkey("CameraDistanceDecrease", [this]() {
            request_target_arm_length_adjust(-1);
        });

        register_configured_hotkey("CameraDistanceReset", [this]() {
            request_target_arm_length_reset();
        });

        register_configured_hotkey("CameraSideIncrease", [this]() {
            request_camera_y_adjust(1);
        });

        register_configured_hotkey("CameraSideDecrease", [this]() {
            request_camera_y_adjust(-1);
        });

        register_configured_hotkey("CameraSideReset", [this]() {
            request_camera_y_reset();
        });

        register_configured_hotkey("CameraHeightIncrease", [this]() {
            request_camera_z_adjust(1);
        });

        register_configured_hotkey("CameraHeightDecrease", [this]() {
            request_camera_z_adjust(-1);
        });

        register_configured_hotkey("CameraHeightReset", [this]() {
            request_camera_z_reset();
        });

        register_configured_hotkey("FixedYawIncrease", [this]() {
            request_fixed_yaw_offset_adjust(1);
        });

        register_configured_hotkey("FixedYawDecrease", [this]() {
            request_fixed_yaw_offset_adjust(-1);
        });

        register_configured_hotkey("FixedYawReset", [this]() {
            request_fixed_yaw_offset_reset();
        });
    }

    auto AbioticThirdPersonCpp::request_toggle() -> void
    {
        m_pending_camera_toggle_count.fetch_add(1);
        Output::send<LogLevel::Warning>(STR("[AbioticThirdPersonCpp] ToggleThirdPerson queued for game thread.\n"));
    }

    auto AbioticThirdPersonCpp::request_target_arm_length_adjust(int steps) -> void
    {
        m_pending_target_arm_length_steps.fetch_add(steps);
        Output::send<LogLevel::Warning>(
            STR("[AbioticThirdPersonCpp] CameraDistance{} queued for game thread.\n"),
            steps >= 0 ? STR("Increase") : STR("Decrease"));
    }

    auto AbioticThirdPersonCpp::request_camera_y_adjust(int steps) -> void
    {
        m_pending_camera_y_steps.fetch_add(steps);
        Output::send<LogLevel::Warning>(
            STR("[AbioticThirdPersonCpp] CameraSide{} queued for game thread.\n"),
            steps >= 0 ? STR("Increase") : STR("Decrease"));
    }

    auto AbioticThirdPersonCpp::request_camera_z_adjust(int steps) -> void
    {
        m_pending_camera_z_steps.fetch_add(steps);
        Output::send<LogLevel::Warning>(
            STR("[AbioticThirdPersonCpp] CameraHeight{} queued for game thread.\n"),
            steps >= 0 ? STR("Increase") : STR("Decrease"));
    }

    auto AbioticThirdPersonCpp::request_camera_preset_reset() -> void
    {
        m_pending_camera_preset_reset_count.fetch_add(1);
        Output::send<LogLevel::Warning>(
            STR("[AbioticThirdPersonCpp] FullReset queued for game thread.\n"));
    }

    auto AbioticThirdPersonCpp::request_target_arm_length_reset() -> void
    {
        m_pending_target_arm_length_reset_count.fetch_add(1);
        Output::send<LogLevel::Warning>(
            STR("[AbioticThirdPersonCpp] CameraDistanceReset queued for game thread.\n"));
    }

    auto AbioticThirdPersonCpp::request_camera_y_reset() -> void
    {
        m_pending_camera_y_reset_count.fetch_add(1);
        Output::send<LogLevel::Warning>(
            STR("[AbioticThirdPersonCpp] CameraSideReset queued for game thread.\n"));
    }

    auto AbioticThirdPersonCpp::request_camera_z_reset() -> void
    {
        m_pending_camera_z_reset_count.fetch_add(1);
        Output::send<LogLevel::Warning>(
            STR("[AbioticThirdPersonCpp] CameraHeightReset queued for game thread.\n"));
    }

    auto AbioticThirdPersonCpp::request_fixed_yaw_offset_adjust(int steps) -> void
    {
        m_pending_fixed_yaw_offset_steps.fetch_add(steps);
        Output::send<LogLevel::Warning>(
            STR("[AbioticThirdPersonCpp] FixedYaw{} queued for game thread.\n"),
            steps >= 0 ? STR("Increase") : STR("Decrease"));
    }

    auto AbioticThirdPersonCpp::request_fixed_yaw_offset_reset() -> void
    {
        m_pending_fixed_yaw_offset_reset_count.fetch_add(1);
        Output::send<LogLevel::Warning>(
            STR("[AbioticThirdPersonCpp] FixedYawReset queued for game thread.\n"));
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
        save_camera_config(STR("CameraDistance adjust"));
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
        save_camera_config(STR("CameraSide adjust"));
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
        save_camera_config(STR("CameraHeight adjust"));
        reapply_camera_preset_if_needed(std::format(L"RelativeLocation.Z {:+.0f}", delta));
    }

    auto AbioticThirdPersonCpp::on_camera_preset_reset_requested() -> void
    {
        m_camera_target_arm_length = kBaselineTargetArmLength;
        m_camera_relative_x = kBaselineCameraRelativeX;
        m_camera_relative_y = kBaselineCameraRelativeY;
        m_camera_relative_z = kBaselineCameraRelativeZ;
        m_fixed_yaw_offset = 0.0;
        save_camera_config(STR("FullReset"));
        apply_fixed_yaw_offset(STR("Fixed yaw reset by full preset reset"));
        reapply_camera_preset_if_needed(STR("Reset baseline"));
    }

    auto AbioticThirdPersonCpp::on_target_arm_length_reset_requested() -> void
    {
        m_camera_target_arm_length = kBaselineTargetArmLength;
        save_camera_config(STR("CameraDistance reset"));
        reapply_camera_preset_if_needed(STR("TargetArmLength reset"));
    }

    auto AbioticThirdPersonCpp::on_camera_y_reset_requested() -> void
    {
        m_camera_relative_y = kBaselineCameraRelativeY;
        save_camera_config(STR("CameraSide reset"));
        reapply_camera_preset_if_needed(STR("RelativeLocation.Y reset"));
    }

    auto AbioticThirdPersonCpp::on_camera_z_reset_requested() -> void
    {
        m_camera_relative_z = kBaselineCameraRelativeZ;
        save_camera_config(STR("CameraHeight reset"));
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
        save_camera_config(STR("FixedYaw adjust"));
        apply_fixed_yaw_offset(std::format(L"Fixed yaw {:+.0f}", delta));
    }

    auto AbioticThirdPersonCpp::on_fixed_yaw_offset_reset_requested() -> void
    {
        m_fixed_yaw_offset = 0.0;
        save_camera_config(STR("FixedYaw reset"));
        apply_fixed_yaw_offset(STR("Fixed yaw reset"));
    }
} // namespace RC::AbioticThirdPersonCpp
