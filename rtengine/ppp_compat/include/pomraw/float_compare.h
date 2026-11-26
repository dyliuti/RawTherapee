#pragma once

#include <functional>
#include <type_traits>

namespace pomraw {

// Intentional exact floating-point comparisons.
//
// This pipeline reproduces a frozen reference engine bit-for-bit, so many
// comparisons must be exact by design (sentinel values, piecewise-curve
// joints, guard clauses for division). These helpers keep the semantics of
// the built-in operators (including the usual arithmetic conversions)
// while making the intent explicit at each call site.
template <typename A, typename B>
inline bool exact_eq(A a, B b)
{
    using C = std::common_type_t<A, B>;
    return std::equal_to<C>{}(static_cast<C>(a), static_cast<C>(b));
}

template <typename A, typename B>
inline bool exact_ne(A a, B b)
{
    using C = std::common_type_t<A, B>;
    return std::not_equal_to<C>{}(static_cast<C>(a), static_cast<C>(b));
}

} // namespace pomraw
