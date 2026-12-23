#include "c_format.h"

#include <charconv>

namespace mamba::detail {
    namespace {
        bool decimal(std::string_view& format) {
            if (format.empty() || format.front() < '0' || format.front() > '9') return true;
            const auto end = format.data() + format.size();
            int value;
            const auto result = std::from_chars(format.data(), end, value);
            if (result.ec != std::errc{}) return false;
            format.remove_prefix(result.ptr - format.data());
            return true;
        }

        type_symbol promoted(type_symbol type) {
            if (type == type_symbol::single) return type_symbol::real;
            const auto bits = integer_width(type);
            if (type == type_symbol::boolean || bits == 8 || bits == 16) return type_symbol::integer;
            return type;
        }
    }

    printf_check check_printf(std::string_view format, std::span<const printf_argument> arguments,
                              const c_header_calls& abi) {
        using enum printf_check;
        while (true) {
            const auto percent = format.find('%');
            if (percent == format.npos) return arguments.empty() ? valid : mismatch;
            format.remove_prefix(percent + 1);
            if (format.starts_with('%')) {
                format.remove_prefix(1);
                continue;
            }
            const auto flags = format.substr(0, format.find_first_not_of("-+ #0"));
            format.remove_prefix(flags.size());
            if (!decimal(format)) return unverified;
            const bool precision = format.starts_with('.');
            if (precision) {
                format.remove_prefix(1);
                if (!decimal(format)) return unverified;
            }
            std::string_view length;
            if (format.starts_with("ll") || format.starts_with("hh")) length = format.substr(0, 2);
            else if (format.starts_with('l') || format.starts_with('h') || format.starts_with('z'))
                length = format.substr(0, 1);
            format.remove_prefix(length.size());
            if (format.empty()) return unverified;
            const char conversion = format.front();
            format.remove_prefix(1);

            // Accept only conversions whose complete argument contract we
            // can prove. In particular, never interpret %n as a scalar read.
            type_symbol expected;
            if (std::string_view("diuoxX").contains(conversion)) {
                const bool sign = conversion == 'd' || conversion == 'i';
                if (!sign && flags.find_first_of("+ ") != flags.npos) return unverified;
                if ((sign || conversion == 'u') && flags.contains('#')) return unverified;
                unsigned width = 32;
                if (length == "l") width = abi.long_width;
                if (length == "ll") width = 64;
                if (length == "z") width = abi.size_width;
                if (!width) return unverified;
                // Both signed and unsigned char/short promote to int.
                expected = length.starts_with('h') ? type_symbol::integer : integer_type(width, !sign);
            } else if (std::string_view("aAeEfFgG").contains(conversion)) {
                if (!length.empty() && length != "l") return unverified;
                expected = type_symbol::real;
            } else if (conversion == 'c' || conversion == 's') {
                if (!length.empty() || flags.find_first_not_of('-') != flags.npos) return unverified;
                if (conversion == 'c' && precision) return unverified;
                expected = conversion == 'c' ? type_symbol::integer : pointer_to(type_symbol::char8, 1);
            } else return unverified;

            if (arguments.empty()) return mismatch;
            const auto arg = arguments.front();
            arguments = arguments.subspan(1);
            if (conversion == 's' && !arg.string_literal) return unverified;
            if (promoted(arg.type) != expected) return mismatch;
        }
    }
}
