#ifndef Z3DK_CORE_SHA256_H
#define Z3DK_CORE_SHA256_H

#include <cstdint>
#include <string>
#include <vector>

namespace z3dk {

// Lowercase hex SHA-256 of `data` (FIPS 180-4).
std::string Sha256Hex(const std::vector<uint8_t>& data);

}  // namespace z3dk

#endif  // Z3DK_CORE_SHA256_H
