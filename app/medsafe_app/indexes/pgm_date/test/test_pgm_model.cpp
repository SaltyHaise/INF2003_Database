/*
 * Unit tests for the C ABI in src/pgm_model.h, against an exact oracle
 * (std::lower_bound / std::upper_bound over the full sorted array).
 *
 * Every model is exported and reloaded before use, because the extension
 * only ever searches models loaded from index pages. The search under test
 * mirrors what the extension's scan does: lower_bound restricted to the
 * window [lo, hi) returned by the model.
 */
#include "pgm_model.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <random>
#include <set>
#include <string>
#include <vector>

namespace {

const int EPSILONS[] = {16, 32, 64, 128, 256};

/* PostgreSQL DateADT limits (utils/date.h, datatype/timestamp.h). */
constexpr int32_t DATE_MIN_VALID = 0 - 2451545;                 /* 4714-11-24 BC */
constexpr int32_t DATE_MAX_VALID = 2147483494 - 2451545 - 1;    /* 5874897-12-31 */
constexpr int32_t DATE_NOBEGIN = INT32_MIN;                     /* -infinity */
constexpr int32_t DATE_NOEND = INT32_MAX;                       /* +infinity */

long failures = 0;
long checks = 0;

#define CHECK(cond, ...)                                                    \
    do {                                                                    \
        checks++;                                                           \
        if (!(cond)) {                                                      \
            if (++failures <= 20) {                                         \
                std::printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
                std::printf(__VA_ARGS__);                                   \
                std::printf("\n");                                          \
            }                                                               \
        }                                                                   \
    } while (0)

/* Build, export, free, and reload; returns the reloaded model. */
PgmModel *build_loaded(int eps, const std::vector<int64_t> &keys) {
    PgmModel *built;
    int rc = pgm_model_build(eps, keys.data(), keys.size(), &built);
    CHECK(rc == PGM_OK, "build eps=%d n=%zu: %s", eps, keys.size(), pgm_model_strerror(rc));
    if (rc != PGM_OK)
        return nullptr;

    PgmModelInfo info;
    pgm_model_info(built, &info);
    std::vector<PgmSegment> segs(info.n_segments);
    std::vector<uint32_t> levels(info.n_levels);
    pgm_model_export(built, segs.data(), levels.data());

    PgmModel *loaded;
    rc = pgm_model_load(eps, info.n, info.first_key, segs.data(), segs.size(),
                        levels.data(), levels.size(), &loaded);
    CHECK(rc == PGM_OK, "load eps=%d n=%zu: %s", eps, keys.size(), pgm_model_strerror(rc));

    /* The reloaded model must answer exactly like the trained one. */
    if (rc == PGM_OK) {
        for (size_t i = 0; i < keys.size(); i += 1 + keys.size() / 1000) {
            size_t a, b, c, d;
            pgm_model_search(built, keys[i], &a, &b);
            pgm_model_search(loaded, keys[i], &c, &d);
            CHECK(a == c && b == d, "round trip differs at key %lld", (long long) keys[i]);
        }
    }
    pgm_model_free(built);
    return rc == PGM_OK ? loaded : nullptr;
}

struct WindowStats {
    size_t max_width = 0;
    double sum_width = 0;
    size_t probes = 0;
};

/* lower_bound of `key` via the model; checks it against the oracle. */
size_t model_lower_bound(const PgmModel *m, int eps, const std::vector<int64_t> &keys,
                         int64_t key, WindowStats &st) {
    size_t n = keys.size(), lo, hi;
    pgm_model_search(m, key, &lo, &hi);

    CHECK(lo <= hi && hi <= n, "window [%zu,%zu) out of [0,%zu]", lo, hi, n);
    CHECK(hi - lo <= 2 * (size_t) eps + 2, "window width %zu > 2*%d+2", hi - lo, eps);
    st.max_width = std::max(st.max_width, hi - lo);
    st.sum_width += hi - lo;
    st.probes++;

    lo = std::min(lo, n);
    hi = std::min(std::max(hi, lo), n);
    size_t got = std::lower_bound(keys.begin() + lo, keys.begin() + hi, key) - keys.begin();
    size_t want = std::lower_bound(keys.begin(), keys.end(), key) - keys.begin();
    CHECK(got == want, "eps=%d n=%zu key=%lld: got %zu want %zu (window [%zu,%zu))",
          eps, n, (long long) key, got, want, lo, hi);
    CHECK(lo <= want && want <= hi, "eps=%d key=%lld: true position %zu outside [%zu,%zu]",
          eps, (long long) key, want, lo, hi);
    return got;
}

/* Probe keys: every key and its neighbours, the date extremes, and random
 * values around and beyond the key range. */
std::vector<int64_t> probes_for(const std::vector<int64_t> &keys, std::mt19937_64 &rng,
                                size_t n_random) {
    std::vector<int64_t> p;
    for (int64_t k : keys) {
        p.push_back(k - 1);
        p.push_back(k);
        p.push_back(k + 1);
    }
    for (int64_t x : {(int64_t) DATE_NOBEGIN, (int64_t) DATE_NOBEGIN + 1, (int64_t) DATE_MIN_VALID,
                      (int64_t) -1, (int64_t) 0, (int64_t) 1, (int64_t) DATE_MAX_VALID,
                      (int64_t) DATE_NOEND - 1, (int64_t) DATE_NOEND, (int64_t) DATE_NOEND + 1,
                      (int64_t) DATE_NOBEGIN - 1, std::numeric_limits<int64_t>::min(),
                      std::numeric_limits<int64_t>::max()})
        p.push_back(x);
    int64_t span = keys.back() - keys.front();
    std::uniform_int_distribution<int64_t> d(keys.front() - span / 10 - 100,
                                             keys.back() + span / 10 + 100);
    for (size_t i = 0; i < n_random; i++)
        p.push_back(d(rng));
    return p;
}

/* Checks lower_bound, equality, and range lookups for one dataset. */
void check_keys(const std::string &name, std::vector<int32_t> dates, std::mt19937_64 &rng,
                size_t n_random = 20000, bool print_stats = false) {
    std::sort(dates.begin(), dates.end());
    dates.erase(std::unique(dates.begin(), dates.end()), dates.end());
    std::vector<int64_t> keys(dates.begin(), dates.end());
    std::vector<int64_t> probes = probes_for(keys, rng, n_random);
    long before = failures;

    for (int eps : EPSILONS) {
        PgmModel *m = build_loaded(eps, keys);
        if (!m)
            continue;
        WindowStats st;
        for (int64_t k : probes)
            model_lower_bound(m, eps, keys, k, st);

        /* Range [a, b] inclusive = positions [lb(a), lb(b+1)). Endpoints
         * are int64, so b+1 cannot overflow for any date value. */
        std::uniform_int_distribution<size_t> pick(0, probes.size() - 1);
        for (int i = 0; i < 2000; i++) {
            int64_t a = probes[pick(rng)], b = probes[pick(rng)];
            if (b == std::numeric_limits<int64_t>::max())
                b--;
            size_t s = model_lower_bound(m, eps, keys, a, st);
            size_t e = model_lower_bound(m, eps, keys, b + 1, st);
            size_t ws = std::lower_bound(keys.begin(), keys.end(), a) - keys.begin();
            size_t we = std::upper_bound(keys.begin(), keys.end(), b) - keys.begin();
            if (a > b)
                CHECK(e <= s, "contradictory range [%lld,%lld] non-empty", (long long) a, (long long) b);
            else
                CHECK(s == ws && e == we, "range [%lld,%lld]", (long long) a, (long long) b);
        }
        /* Equality: present keys hit exactly one position, absent keys none. */
        for (size_t i = 0; i < keys.size(); i += 1 + keys.size() / 5000) {
            size_t s = model_lower_bound(m, eps, keys, keys[i], st);
            size_t e = model_lower_bound(m, eps, keys, keys[i] + 1, st);
            CHECK(s == i && e == i + 1, "equality key=%lld", (long long) keys[i]);
        }

        if (print_stats) {
            PgmModelInfo info;
            pgm_model_info(m, &info);
            std::printf("  %-26s eps=%3d n=%8llu leaf_segs=%6u all_segs=%6u levels=%u "
                        "bytes=%8llu window max=%3zu mean=%6.1f\n",
                        name.c_str(), eps, (unsigned long long) info.n, info.leaf_segments,
                        info.n_segments, info.n_levels - 1,
                        (unsigned long long) info.size_in_bytes, st.max_width,
                        st.sum_width / st.probes);
        }
        pgm_model_free(m);
    }
    std::printf("%s %s (%zu distinct keys)\n", failures == before ? "ok  " : "FAIL",
                name.c_str(), keys.size());
}

/*
 * Duplicate dates, handled as the index will store them: distinct keys
 * plus each key's first row number (its posting run start). The rows
 * returned for [a, b] must equal the oracle's equal_range over the raw rows.
 */
void check_rows(const std::string &name, std::vector<int32_t> rows, std::mt19937_64 &rng) {
    std::sort(rows.begin(), rows.end());
    std::vector<int64_t> keys;
    std::vector<size_t> first_row;
    for (size_t i = 0; i < rows.size(); i++)
        if (i == 0 || rows[i] != rows[i - 1]) {
            keys.push_back(rows[i]);
            first_row.push_back(i);
        }
    first_row.push_back(rows.size());   /* run end of the last key */
    std::vector<int64_t> probes = probes_for(keys, rng, 5000);
    long before = failures;

    for (int eps : EPSILONS) {
        PgmModel *m = build_loaded(eps, keys);
        if (!m)
            continue;
        WindowStats st;
        std::uniform_int_distribution<size_t> pick(0, probes.size() - 1);
        for (int i = 0; i < 5000; i++) {
            int64_t a = probes[pick(rng)];
            int64_t b = i % 2 ? a : probes[pick(rng)];  /* half equality, half range */
            if (a > b)
                std::swap(a, b);
            if (b == std::numeric_limits<int64_t>::max())
                b--;
            size_t r0 = first_row[model_lower_bound(m, eps, keys, a, st)];
            size_t r1 = first_row[model_lower_bound(m, eps, keys, b + 1, st)];
            size_t w0 = std::lower_bound(rows.begin(), rows.end(), a) - rows.begin();
            size_t w1 = std::upper_bound(rows.begin(), rows.end(), b) - rows.begin();
            CHECK(r0 == w0 && r1 == w1, "%s eps=%d rows for [%lld,%lld]: [%zu,%zu) want [%zu,%zu)",
                  name.c_str(), eps, (long long) a, (long long) b, r0, r1, w0, w1);
        }
        pgm_model_free(m);
    }
    std::printf("%s %s (%zu rows, %zu distinct)\n", failures == before ? "ok  " : "FAIL",
                name.c_str(), rows.size(), keys.size());
}

void check_errors() {
    long before = failures;
    PgmModel *m = reinterpret_cast<PgmModel *>(1);
    std::vector<int64_t> good = {1, 5, 9};

    CHECK(pgm_model_build(64, good.data(), 0, &m) == PGM_ERR_ARG && m == nullptr, "empty");
    for (int eps : {0, 1, 63, 512, -64})
        CHECK(pgm_model_build(eps, good.data(), 3, &m) == PGM_ERR_ARG, "eps %d", eps);
    std::vector<int64_t> unsorted = {1, 9, 5}, dup = {1, 5, 5};
    CHECK(pgm_model_build(64, unsorted.data(), 3, &m) == PGM_ERR_ARG, "unsorted");
    CHECK(pgm_model_build(64, dup.data(), 3, &m) == PGM_ERR_ARG, "duplicate");
    std::vector<int64_t> sent = {1, std::numeric_limits<int64_t>::max()};
    CHECK(pgm_model_build(64, sent.data(), 2, &m) == PGM_ERR_ARG, "sentinel key");

    /* Corrupted exports must be rejected, never loaded. */
    std::vector<int64_t> keys;
    std::mt19937_64 g(7);
    for (int64_t i = 0, k = 0; i < 100000; i++) {
        int64_t r = g() % 1000;
        keys.push_back(k += 1 + r * r / 100);       /* heavy-tailed gaps */
    }
    PgmModel *b;
    CHECK(pgm_model_build(16, keys.data(), keys.size(), &b) == PGM_OK, "build");
    if (b == nullptr)
        return;
    PgmModelInfo info;
    pgm_model_info(b, &info);
    CHECK(info.n_levels >= 3, "want a multi-level model for this test, got %u", info.n_levels);
    if (info.n_levels < 3) {
        pgm_model_free(b);
        return;
    }
    std::vector<PgmSegment> segs(info.n_segments);
    std::vector<uint32_t> lv(info.n_levels);
    pgm_model_export(b, segs.data(), lv.data());
    pgm_model_free(b);

    auto load = [&](uint64_t n, int64_t fk, std::vector<PgmSegment> s, std::vector<uint32_t> l) {
        PgmModel *x = reinterpret_cast<PgmModel *>(1);
        int rc = pgm_model_load(16, n, fk, s.data(), s.size(), l.data(), l.size(), &x);
        if (rc == PGM_OK)
            pgm_model_free(x);
        else
            CHECK(x == nullptr, "out not cleared on error");
        return rc;
    };
    CHECK(load(info.n, info.first_key, segs, lv) == PGM_OK, "intact model");
    CHECK(load(0, info.first_key, segs, lv) == PGM_ERR_CORRUPT, "n = 0");
    CHECK(load(info.n, info.first_key + 1, segs, lv) == PGM_ERR_CORRUPT, "first_key");
    {
        auto l = lv; l.back()--;
        CHECK(load(info.n, info.first_key, segs, l) == PGM_ERR_CORRUPT, "levels end");
    }
    {
        auto l = lv; l.pop_back();
        CHECK(load(info.n, info.first_key, segs, l) == PGM_ERR_CORRUPT, "levels truncated");
    }
    {
        auto s = segs; s[lv[1] - 1].key = 42;
        CHECK(load(info.n, info.first_key, s, lv) == PGM_ERR_CORRUPT, "leaf sentinel");
    }
    {
        auto s = segs; s[1].key = std::numeric_limits<int64_t>::max();
        CHECK(load(info.n, info.first_key, s, lv) == PGM_ERR_CORRUPT, "early sentinel");
    }
    {
        auto s = segs; std::swap(s[3].key, s[4].key);
        CHECK(load(info.n, info.first_key, s, lv) == PGM_ERR_CORRUPT, "unsorted level");
    }
    {
        auto s = segs; s[5].intercept = (uint32_t) info.n + 1;
        CHECK(load(info.n, info.first_key, s, lv) == PGM_ERR_CORRUPT, "leaf intercept");
    }
    {
        auto s = segs; s[lv[1]].intercept = lv[1] + 1;
        CHECK(load(info.n, info.first_key, s, lv) == PGM_ERR_CORRUPT, "upper intercept");
    }
    {
        auto s = segs; s[2].slope = std::nanf("");
        CHECK(load(info.n, info.first_key, s, lv) == PGM_ERR_CORRUPT, "NaN slope");
    }
    {
        PgmModel *x;
        CHECK(pgm_model_load(48, info.n, info.first_key, segs.data(), segs.size(), lv.data(),
                             lv.size(), &x) == PGM_ERR_ARG, "load eps");
    }
    std::printf("%s error handling\n", failures == before ? "ok  " : "FAIL");
}

}  // namespace

int main() {
    std::mt19937_64 rng(20261102);
    auto uni = [&](int64_t lo, int64_t hi) {
        return (int32_t) std::uniform_int_distribution<int64_t>(lo, hi)(rng);
    };
    auto distinct_random = [&](size_t n, int64_t lo, int64_t hi) {
        std::set<int32_t> s;
        while (s.size() < n)
            s.insert(uni(lo, hi));
        return std::vector<int32_t>(s.begin(), s.end());
    };

    check_errors();

    /* Small and edge-case key sets. */
    check_keys("one key (2000-01-01)", {0}, rng);
    check_keys("one key (pre-2000)", {-10000}, rng);
    check_keys("one key (+infinity)", {DATE_NOEND}, rng);
    check_keys("one key (-infinity)", {DATE_NOBEGIN}, rng);
    check_keys("two keys", {-1, 1}, rng);
    check_keys("infinities + dates", {DATE_NOBEGIN, -800, -1, 0, 1, 9000, DATE_NOEND}, rng);
    /* Fewer keys than epsilon, with steep segments next to +-infinity. */
    check_keys("tiny n near +infinity", {DATE_NOEND - 9, DATE_NOEND - 5, DATE_NOEND - 4, DATE_NOEND - 1,
                                         DATE_NOEND}, rng);
    check_keys("tiny n near -infinity", {DATE_NOBEGIN, DATE_NOBEGIN + 1, DATE_NOBEGIN + 3, DATE_NOBEGIN + 4},
               rng);
    for (int n = 2; n <= 300; n += 37) {
        std::vector<int32_t> v;
        for (int i = 0; i < n; i++)
            v.push_back(DATE_NOEND - 3 * n + i * 2 + (i % 3));
        check_keys("steep small set n=" + std::to_string(n), v, rng, 2000);
    }
    check_keys("valid date limits", {DATE_MIN_VALID, DATE_MIN_VALID + 1, 0, DATE_MAX_VALID - 1,
                                     DATE_MAX_VALID}, rng);
    {
        std::vector<int32_t> v;
        for (int32_t d = -5000; d <= 5000; d++)
            v.push_back(d);
        check_keys("consecutive across 2000", v, rng);
    }
    {
        /* Mimics medsafety: 106 distinct dates over 3341 days, denser recently. */
        std::vector<int32_t> v;
        std::set<int32_t> s;
        int32_t last = 9799;                     /* 2026-10-30 as DateADT */
        while (s.size() < 106) {
            double u = std::uniform_real_distribution<double>(0, 1)(rng);
            s.insert(last - (int32_t) (3341 * u * u));
        }
        check_keys("medsafety-like 106 dates", std::vector<int32_t>(s.begin(), s.end()), rng);
    }
    {
        std::vector<int32_t> v;
        int32_t d = -20000;
        std::geometric_distribution<int> gap(0.05);
        for (int i = 0; i < 50000; i++)
            v.push_back(d += 1 + gap(rng));
        check_keys("irregular geometric gaps", v, rng);
    }
    {
        std::vector<int32_t> v;
        int32_t d = -100000;
        for (int c = 0; c < 200; c++) {          /* dense bursts, big jumps */
            for (int i = 0; i < 300; i++)
                v.push_back(d += 1);
            d += uni(1000, 200000);
        }
        check_keys("clustered", v, rng);
    }
    {
        std::vector<int32_t> v;
        double d = 1;
        while (d < 2.0e9) {
            v.push_back((int32_t) d);
            d = d * 1.0005 + 1;
        }
        check_keys("exponential gaps", v, rng);
    }
    check_keys("sparse over full date range", distinct_random(1000, DATE_MIN_VALID, DATE_MAX_VALID),
               rng);

    /* Duplicate dates (row level). */
    check_rows("all identical dates", std::vector<int32_t>(10000, 9799), rng);
    {
        std::vector<int32_t> r;
        for (int d = 0; d < 300; d++) {          /* Zipf-like run lengths */
            int len = 1 + 3000 / (d + 1);
            for (int i = 0; i < len; i++)
                r.push_back(-1500 + d * 7);
        }
        check_rows("many duplicates", r, rng);
    }
    {
        std::vector<int32_t> r;
        for (int i = 0; i < 110; i++)
            r.push_back(uni(9799 - 3341, 9798));
        for (int i = 0; i < 10; i++)
            r.push_back(9799);                   /* the 10-row load-day spike */
        check_rows("medsafety-like 120 rows", r, rng);
    }
    {
        std::vector<int32_t> r;
        for (int i = 0; i < 200000; i++)
            r.push_back(uni(-3650, 3650));
        r.push_back(DATE_NOBEGIN);
        r.push_back(DATE_NOEND);
        r.push_back(DATE_NOEND);
        check_rows("200k rows uniform + infinities", r, rng);
    }

    /* Large key sets, with model statistics per epsilon. */
    std::printf("\nmodel statistics (window = hi - lo over all probes):\n");
    {
        std::vector<int32_t> v;
        for (int32_t d = 0; d < 1000000; d++)
            v.push_back(d - 500000);
        check_keys("1M consecutive", v, rng, 100000, true);
    }
    {
        std::vector<int32_t> v;
        for (int i = 0; i < 1000000; i++) {      /* density rising quadratically */
            double u = (double) i / 1000000;
            v.push_back((int32_t) (-3000000 + 6000000 * u * u) + i);
        }
        check_keys("1M skewed", v, rng, 100000, true);
    }
    check_keys("2M random over full range", distinct_random(2000000, DATE_MIN_VALID, DATE_MAX_VALID),
               rng, 100000, true);

    std::printf("\n%ld checks, %ld failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
