// SPDX-License-Identifier: BSD-3-Clause
// Copyright (C) 2026 Kevin H. Patterson

#pragma once

#include <stdexcept>

namespace zar {

// The archive's contents violate the format (FORMAT.md) or are damaged.
struct FormatError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// The archive ends before data it refers to.
struct TruncatedError : FormatError {
    TruncatedError() : FormatError("archive is truncated") {}
};

// Something a thin archive (§5.7) left out was asked for. It isn't damage.
struct AbsentError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// A thin archive lacks something its signature doesn't allow it to. Not a
// FormatError, so a reader doesn't go looking for a better copy of the index.
struct ThinRuleError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

} // namespace zar
