#pragma once

// Modular exponentiation on big numbers, for the kernel's XcModExp: result = base ^ exponent mod modulus. Numbers are
// arrays of `n` 32-bit words, least significant first (the Xbox's order). XNet uses it for the key exchange of a
// connection (a 768-bit group: n = 24). Plain arithmetic: Montgomery's multiplication for an odd modulus (every
// prime), shift-and-subtract for an even one; not constant-time (no secret is being protected from a timing attack
// on the same PC that runs the game).

#include <cstdint>
#include <vector>

namespace xport::pc {

namespace modexp_detail {

using Words = std::vector<uint32_t>;

inline bool at_least(const Words& a, const Words& m) {  // a >= m, same length
    for (size_t i = a.size(); i-- > 0;)
        if (a[i] != m[i]) return a[i] > m[i];
    return true;
}

inline void subtract(Words& a, const Words& m) {  // a -= m (wraps)
    int64_t borrow = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        const int64_t d = static_cast<int64_t>(a[i]) - m[i] - borrow;
        a[i] = static_cast<uint32_t>(d);
        borrow = d < 0 ? 1 : 0;
    }
}

// a = (2 * a + bit) mod m, for a < m.
inline void double_add(Words& a, const Words& m, uint32_t bit) {
    uint32_t carry = bit;
    for (size_t i = 0; i < a.size(); ++i) {
        const uint32_t next = a[i] >> 31;
        a[i] = (a[i] << 1) | carry;
        carry = next;
    }
    if (carry || at_least(a, m)) subtract(a, m);
}

// a mod m, by the bits of a from the top.
inline Words reduce(const Words& a, const Words& m) {
    Words r(m.size(), 0);
    for (size_t i = a.size(); i-- > 0;)
        for (int b = 31; b >= 0; --b) double_add(r, m, (a[i] >> b) & 1);
    return r;
}

// (a * b) mod m by double-and-add: for an even modulus.
inline Words multiply_slowly(const Words& a, const Words& b, const Words& m) {
    Words r(m.size(), 0), a_mod = a;
    for (size_t i = b.size(); i-- > 0;) {
        for (int bit = 31; bit >= 0; --bit) {
            double_add(r, m, 0);
            if ((b[i] >> bit) & 1) {
                uint32_t carry = 0;
                for (size_t k = 0; k < r.size(); ++k) {
                    const uint64_t s = static_cast<uint64_t>(r[k]) + a_mod[k] + carry;
                    r[k] = static_cast<uint32_t>(s);
                    carry = static_cast<uint32_t>(s >> 32);
                }
                if (carry || at_least(r, m)) subtract(r, m);
            }
        }
    }
    return r;
}

// Montgomery product a * b / 2^(32 n) mod m (CIOS), for odd m, a and b below m.
inline Words montgomery(const Words& a, const Words& b, const Words& m, uint32_t m_inverse) {
    const size_t n = m.size();
    std::vector<uint32_t> t(n + 2, 0);
    for (size_t i = 0; i < n; ++i) {
        uint64_t carry = 0;
        for (size_t j = 0; j < n; ++j) {
            const uint64_t s = static_cast<uint64_t>(t[j]) + static_cast<uint64_t>(a[j]) * b[i] + carry;
            t[j] = static_cast<uint32_t>(s);
            carry = s >> 32;
        }
        uint64_t s = static_cast<uint64_t>(t[n]) + carry;
        t[n] = static_cast<uint32_t>(s);
        t[n + 1] = static_cast<uint32_t>(s >> 32);
        const uint32_t q = t[0] * m_inverse;
        carry = (static_cast<uint64_t>(t[0]) + static_cast<uint64_t>(q) * m[0]) >> 32;
        for (size_t j = 1; j < n; ++j) {
            const uint64_t u = static_cast<uint64_t>(t[j]) + static_cast<uint64_t>(q) * m[j] + carry;
            t[j - 1] = static_cast<uint32_t>(u);
            carry = u >> 32;
        }
        s = static_cast<uint64_t>(t[n]) + carry;
        t[n - 1] = static_cast<uint32_t>(s);
        t[n] = t[n + 1] + static_cast<uint32_t>(s >> 32);
    }
    Words r(t.begin(), t.begin() + n);
    if (t[n] || at_least(r, m)) subtract(r, m);
    return r;
}

}  // namespace modexp_detail

// result = base ^ exponent mod modulus. False (result untouched) for n = 0 or a modulus of 0. `result` may be one of the
// inputs.
inline bool mod_exp(uint32_t* result, const uint32_t* base, const uint32_t* exponent, const uint32_t* modulus, uint32_t n) {
    using namespace modexp_detail;
    if (!n) return false;
    const Words m(modulus, modulus + n), e(exponent, exponent + n);
    bool zero = true;
    for (uint32_t w : m) zero = zero && w == 0;
    if (zero) return false;
    Words out(n, 0);
    const Words b = reduce(Words(base, base + n), m);
    Words one(n, 0);
    one[0] = 1;
    one = reduce(one, m);  // 1, or 0 when the modulus is 1
    if (m[0] & 1) {
        uint32_t inverse = m[0];  // the inverse of m[0] modulo 2^32, by Newton's iteration (each step doubles the bits)
        for (int i = 0; i < 5; ++i) inverse *= 2 - m[0] * inverse;
        inverse = 0 - inverse;
        Words r2 = one;  // 2^(32 n) squared mod m: 2n * 32 doublings of 1
        for (size_t i = 0; i < 2u * n * 32u; ++i) double_add(r2, m, 0);
        const Words in_montgomery = montgomery(b, r2, m, inverse);
        out = montgomery(one, r2, m, inverse);  // 1 in Montgomery form
        for (size_t i = n; i-- > 0;) {
            for (int bit = 31; bit >= 0; --bit) {
                out = montgomery(out, out, m, inverse);
                if ((e[i] >> bit) & 1) out = montgomery(out, in_montgomery, m, inverse);
            }
        }
        Words plain(n, 0);
        plain[0] = 1;
        out = montgomery(out, plain, m, inverse);
    } else {
        out = one;
        for (size_t i = n; i-- > 0;) {
            for (int bit = 31; bit >= 0; --bit) {
                out = multiply_slowly(out, out, m);
                if ((e[i] >> bit) & 1) out = multiply_slowly(out, b, m);
            }
        }
    }
    for (uint32_t i = 0; i < n; ++i) result[i] = out[i];
    return true;
}

}  // namespace xport::pc
