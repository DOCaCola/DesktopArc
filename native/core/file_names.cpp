// SPDX-License-Identifier: MPL-2.0
#include "files.hpp"
namespace arc::files {
namespace {
bool invalid(char c) {
    return uint8_t(c) < 32 || std::string_view("\\/:*?\"<>|").find(c) != std::string_view::npos;
}
size_t reserved(std::string_view name) {
    auto stem = name.substr(0, name.find('.'));
    while (stem.ends_with(' '))
        stem.remove_suffix(1);
    std::string s(stem);
    for (auto &c : s)
        if (c >= 'a' && c <= 'z')
            c -= 32;
    if (s == "CON" || s == "PRN" || s == "AUX" || s == "NUL" || s == "CONIN$" || s == "CONOUT$")
        return stem.size();
    if (s.starts_with("COM") || s.starts_with("LPT")) {
        auto suffix = s.substr(3);
        if ((suffix.size() == 1 && suffix[0] >= '1' && suffix[0] <= '9') || suffix == "¹" || suffix == "²" ||
            suffix == "³")
            return stem.size();
    }
    return 0;
}
void check(std::string_view name) {
    if (name.empty() || name.ends_with('.') || name.ends_with(' ') || std::ranges::any_of(name, invalid) ||
        reserved(name))
        throw std::invalid_argument("invalid file name");
    size_t units = 0;
    for (size_t i = 0; i < name.size();) {
        auto first = uint8_t(name[i++]);
        unsigned extra = first < 128                      ? 0
                         : first >= 0xc2 && first <= 0xdf ? 1
                         : first >= 0xe0 && first <= 0xef ? 2
                         : first >= 0xf0 && first <= 0xf4 ? 3
                                                          : 4;
        if (extra > 3 || extra > name.size() - i)
            throw std::invalid_argument("invalid UTF-8");
        auto scalar = first & (0x7fu >> (extra ? extra + 1 : 0));
        for (unsigned j = 0; j < extra; j++) {
            auto next = uint8_t(name[i++]);
            if ((next & 0xc0) != 0x80)
                throw std::invalid_argument("invalid UTF-8 continuation");
            scalar = (scalar << 6) | (next & 63);
        }
        if ((extra == 2 && scalar < 0x800) || (extra == 3 && scalar < 0x10000) || scalar > 0x10ffff ||
            (scalar >= 0xd800 && scalar <= 0xdfff))
            throw std::invalid_argument("invalid Unicode scalar");
        units += 1 + (scalar > 0xffff);
        if (units > 255)
            throw std::invalid_argument("file name exceeds 255 UTF-16 code units");
    }
}
} // namespace
Names check_path(std::string_view path) {
    Names parts;
    for (;;) {
        auto end = path.find('/');
        auto part = path.substr(0, end);
        check(part);
        parts.emplace_back(part);
        if (end == path.npos)
            return parts;
        path.remove_prefix(end + 1);
    }
}
std::string numbered(std::string_view name, unsigned n) {
    std::string result(name);
    if (n > 1) {
        auto dot = result.rfind('.');
        result.insert(dot && dot != result.npos ? dot : result.size(), " (" + std::to_string(n) + ")");
    }
    check(result);
    return result;
}
std::string portable_name(std::string name) {
    std::ranges::replace_if(name, invalid, '_');
    while (name.ends_with(' ') || name.ends_with('.'))
        name.pop_back();
    if (name.empty())
        name = "_";
    if (auto at = reserved(name))
        name.insert(at, "_");
    check(name);
    return name;
}
} // namespace arc::files
