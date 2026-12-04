# Non-Windows counterpart of modules/content/builtin_icons.rc. INPUTS lists the
# icons in BuiltinIconKind order, separated by '|'.
string(REPLACE "|" ";" inputs "${INPUTS}")
set(byte "[0-9a-f][0-9a-f]")
string(REPEAT "${byte}" 24 row)
set(arrays "")
set(spans "")
set(count 0)
foreach(input IN LISTS inputs)
    file(READ "${input}" hex HEX)
    string(REGEX REPLACE "(${row})" "\\1\n" hex "${hex}")
    string(REGEX REPLACE "(${byte})" "0x\\1," bytes "${hex}")
    string(APPEND arrays "constexpr std::uint8_t icon_${count}[] = {\n${bytes}\n};\n")
    string(APPEND spans "        std::span<const std::uint8_t>(icon_${count}),\n")
    math(EXPR count "${count} + 1")
endforeach()
file(WRITE "${OUTPUT}" "#include <array>\n#include <cstddef>\n#include <cstdint>\n#include <span>\n\n"
    "namespace nane::detail {\nnamespace {\n${arrays}} // namespace\n\n"
    "std::span<const std::uint8_t> embedded_builtin_icon(std::size_t index) noexcept;\n"
    "std::span<const std::uint8_t> embedded_builtin_icon(const std::size_t index) noexcept {\n"
    "    static constexpr std::array<std::span<const std::uint8_t>, ${count}> icons{\n${spans}    };\n"
    "    return index < icons.size() ? icons[index] : std::span<const std::uint8_t>{};\n}\n"
    "} // namespace nane::detail\n")
