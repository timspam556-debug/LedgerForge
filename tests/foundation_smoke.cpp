#include <array>
#include <concepts>
#include <cstddef>
#include <span>

namespace {
template <std::integral T>
constexpr T sum(std::span<const T> items) noexcept {
    T result{};
    for (const T item : items) {
        result += item;
    }
    return result;
}
}

int main() {
    // Foundation only: exercise C++20 concepts and std::span.
    // This is a compiler/runtime smoke test, not a financial invariant test.
    constexpr std::array values{1, 2, 3};
    static_assert(sum<int>(values) == 6);
    return sum<int>(values) == 6 ? 0 : 1;
}
