#pragma once

#include <algorithm>
#include <initializer_list>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace aum {

// --name value pairs after the subcommand.
class Options {
public:
    Options(int argc, wchar_t** argv, int first) {
        for (int index = first; index < argc; ++index) {
            const std::wstring argument = argv[index];
            if (argument.rfind(L"--", 0) != 0 || index + 1 >= argc) {
                throw std::runtime_error("expected --name value pairs");
            }
            values_[argument.substr(2)] = argv[++index];
        }
    }

    std::wstring Text(const wchar_t* name, const std::wstring& fallback = L"") const {
        const auto found = values_.find(name);
        return found == values_.end() ? fallback : found->second;
    }

    double Number(const wchar_t* name, double fallback) const {
        const auto found = values_.find(name);
        return found == values_.end() ? fallback : std::stod(found->second);
    }

    // Every pair except the named ones, as --name value, for handing on to another command.
    std::vector<std::wstring> Without(std::initializer_list<const wchar_t*> names) const {
        std::vector<std::wstring> rest;
        for (const auto& [name, value] : values_) {
            if (std::none_of(names.begin(), names.end(), [&](const wchar_t* left) { return name == left; })) {
                rest.push_back(L"--" + name);
                rest.push_back(value);
            }
        }
        return rest;
    }

private:
    std::map<std::wstring, std::wstring> values_;
};

}  // namespace aum
