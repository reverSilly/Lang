#pragma once

#include "../ast/Ast.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

#if __has_include(<format>)
#include <format>
#endif

namespace reverSilly::Lang::Runtime {

class Profiler {
public:
    static constexpr size_t kNumIntrinsics = 15;

    static bool enabled() {
        static const bool is_on = []() {
            const char* env = std::getenv("LANG_PROFILE");
            return env != nullptr && std::string_view(env) == "1";
        }();
        return is_on;
    }

    static std::chrono::steady_clock::time_point start_time() {
        static const auto t0 = std::chrono::steady_clock::now();
        return t0;
    }

    static double elapsed_sec() {
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - start_time()).count();
    }

    static uint64_t eval_proto_count() {
        return eval_proto_count_;
    }

    static void record_eval_proto() {
        if (enabled()) {
            ++eval_proto_count_;
        }
    }

    static void record_intrinsic(Ast::RuntimeIntrinsicKind kind) {
        if (enabled()) {
            const auto idx = static_cast<size_t>(kind);
            if (idx < kNumIntrinsics) {
                ++intrinsic_counts_[idx];
            }
        }
    }

    static std::string format_snippet(std::string_view src, size_t max_chars = 100) {
        const bool truncated = src.size() > max_chars;
        const std::string_view head = truncated ? src.substr(0, max_chars) : src;
#if defined(__cpp_lib_format_ranges) && __cpp_lib_format_ranges >= 202207L
        return truncated ? std::format("{:?}...", head) : std::format("{:?}", head);
#else
        std::string out;
        out.reserve(head.size() + (truncated ? 5 : 2));
        out.push_back('"');
        out.append(head);
        out.push_back('"');
        if (truncated) {
            out.append("...");
        }
        return out;
#endif
    }

    static void log_parse(std::string_view src, double elapsed_ms, uint64_t delta_ep) {
        if (!enabled()) {
            return;
        }
        const std::string snippet = format_snippet(src);
        std::fprintf(
            stderr,
            "[profile] [%6.2fs] parse %s (%zu B): %.1f ms (+%llu eval_proto)\n",
            elapsed_sec(),
            snippet.c_str(),
            src.size(),
            elapsed_ms,
            static_cast<unsigned long long>(delta_ep));
        std::fflush(stderr);
    }

    static void log_run(double elapsed_ms, uint64_t delta_ep) {
        if (!enabled()) {
            return;
        }
        std::fprintf(
            stderr,
            "[profile] [%6.2fs] interpreter.run: %.1f ms (+%llu eval_proto)\n",
            elapsed_sec(),
            elapsed_ms,
            static_cast<unsigned long long>(delta_ep));
        std::fflush(stderr);
    }

    static void print_summary() {
        if (!enabled()) {
            return;
        }
        std::fprintf(
            stderr,
            "[profile] total: %.1f ms, eval_proto=%llu\n",
            elapsed_sec() * 1000.0,
            static_cast<unsigned long long>(eval_proto_count_));

        bool any = false;
        for (size_t i = 0; i < kNumIntrinsics; ++i) {
            if (intrinsic_counts_[i] > 0) {
                std::fprintf(
                    stderr,
                    "%s%s=%llu",
                    any ? ", " : "[profile] intrinsics: ",
                    intrinsic_name(static_cast<Ast::RuntimeIntrinsicKind>(i)),
                    static_cast<unsigned long long>(intrinsic_counts_[i]));
                any = true;
            }
        }
        if (any) {
            std::fprintf(stderr, "\n");
        }
        std::fflush(stderr);
    }

    struct SummaryGuard {
        SummaryGuard() { (void)start_time(); }
        ~SummaryGuard() { print_summary(); }
    };

private:
    static const char* intrinsic_name(Ast::RuntimeIntrinsicKind kind) {
        using K = Ast::RuntimeIntrinsicKind;
        switch (kind) {
            case K::FieldMapEmpty:     return "field_map.empty";
            case K::FieldMapIsEmpty:   return "field_map.is_empty";
            case K::FieldMapCount:     return "field_map.count";
            case K::FieldMapGet:       return "field_map.get";
            case K::FieldMapAt:        return "field_map.at";
            case K::FieldMapInsert:    return "field_map.insert";
            case K::FieldMapPtrShape:  return "field_map.ptr_shape";
            case K::InternShape:       return "shapes.intern_shape";
            case K::SymbolByteLen:     return "symbols.byte_len";
            case K::SymbolByteAt:      return "symbols.byte_at";
            case K::SymbolToBytes:     return "symbols.to_bytes";
            case K::SymbolInternBytes: return "symbols.intern_bytes";
            case K::BytesAt:           return "intrinsics.bytes_at";
            case K::BytesSlice:        return "intrinsics.bytes_slice";
            case K::BytesConcat:       return "intrinsics.bytes_concat";
        }
        return "unknown";
    }

    static inline uint64_t eval_proto_count_ = 0;
    static inline std::array<uint64_t, kNumIntrinsics> intrinsic_counts_{};
};

} // namespace reverSilly::Lang::Runtime
