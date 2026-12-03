#pragma once

#include "SymbolHash.h"

#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>

namespace reverSilly::Lang::Utility {

// Per-Runtime-instance reverse-lookup table for 64-bit content-hashed SymbolIds.
// Equality and FieldMap lookup operate directly on SymbolId without touching SymbolPool;
// SymbolPool is consulted only on cold paths (symbol.to_bytes, diagnostics, reification).
class SymbolPool {
private:
    std::unordered_map<SymbolId, std::string> names_;

public:
    SymbolId intern(std::span<const uint8_t> bytes) {
        return intern(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
    }

    SymbolId intern(std::string_view text) {
        const SymbolId id = hash_symbol(text);
        auto [it, inserted] = names_.try_emplace(id, text.data(), text.size());
        if (!inserted && it->second != text) {
            throw std::runtime_error("SymbolPool::intern: 64-bit SymbolId hash collision");
        }
        return id;
    }

    void register_static(SymbolId id, std::string_view text) {
        if (id == 0) return;
        names_.try_emplace(id, text.data(), text.size());
    }

    std::string_view name(SymbolId id) const {
        auto it = names_.find(id);
        if (id == 0 || it == names_.end()) {
            throw std::out_of_range("SymbolPool::name: invalid SymbolId");
        }
        return it->second;
    }

    size_t size() const noexcept {
        return names_.size();
    }
};

} // namespace reverSilly::Lang::Utility

namespace reverSilly::Lang::Runtime {
using Utility::SymbolId;
using Utility::SymbolPool;
} // namespace reverSilly::Lang::Runtime
