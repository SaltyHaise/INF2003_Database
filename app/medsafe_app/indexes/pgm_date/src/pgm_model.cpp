/*
 * pgm_model.cpp — C ABI implementation over pgm::PGMIndex<int64_t, ε>.
 *
 * Exception boundary: every extern "C" function is noexcept. build and load,
 * the only ones that allocate, catch everything and return an error code;
 * the others cannot throw. No C++ exception can unwind into PostgreSQL.
 *
 * Known upstream issue: while building, the library evaluates the last
 * segment at the sentinel key (pgm_index.hpp, build_level), and for steep
 * segments the float -> size_t conversion overflows (UB). On x86-64 the
 * result is a fixed out-of-range value that is clamped afterwards; the unit
 * tests and an independent fuzz run found no wrong search window. The
 * library is kept unmodified.
 * Conversely, nothing here calls PostgreSQL, so no PostgreSQL longjmp can
 * unwind through these C++ frames.
 *
 * Built without -fopenmp on purpose: segmentation must stay single-threaded
 * inside a backend.
 */
#include "pgm_model.h"

#include <cmath>
#include <cstddef>
#include <cstring>
#include <limits>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <vector>

#include "pgm/pgm_index.hpp"

namespace {

constexpr int64_t SENTINEL = std::numeric_limits<int64_t>::max();

}  // namespace

/* Epsilon is a template parameter upstream, so one instantiation per value
 * sits behind this small virtual interface. */
struct PgmModel {
    virtual ~PgmModel() = default;
    virtual void search(int64_t key, size_t *lo, size_t *hi) const = 0;
    virtual void info(PgmModelInfo *info) const = 0;
    virtual void export_to(PgmSegment *segs, uint32_t *levels) const = 0;
};

namespace {

template<size_t E>
class Model final : public PgmModel, private pgm::PGMIndex<int64_t, E> {
    using Base = pgm::PGMIndex<int64_t, E>;
    using Seg = typename Base::Segment;

    static_assert(sizeof(Seg) == sizeof(PgmSegment));
    static_assert(offsetof(Seg, key) == offsetof(PgmSegment, key));
    static_assert(offsetof(Seg, slope) == offsetof(PgmSegment, slope));
    static_assert(offsetof(Seg, intercept) == offsetof(PgmSegment, intercept));
    static_assert(std::is_trivially_copyable_v<Seg>);
    static_assert(Base::sentinel == SENTINEL);

public:
    Model(const int64_t *keys, size_t n) : Base(keys, keys + n) {
        if (this->segments.size() > UINT32_MAX)
            throw std::overflow_error("too many segments");
    }

    /* Load path: caller has validated the data (validate_loaded). */
    Model(uint64_t n, int64_t first_key, const PgmSegment *segs, size_t nsegs,
          const uint32_t *levels, size_t nlevels) {
        this->n = n;
        this->first_key = first_key;
        this->segments.resize(nsegs);
        std::memcpy(this->segments.data(), segs, nsegs * sizeof(Seg));
        this->levels_offsets.assign(levels, levels + nlevels);
    }

    void search(int64_t key, size_t *lo, size_t *hi) const override {
        /*
         * The sentinel stops the library's linear segment scans, so a probe
         * equal to it would run past the level. Every stored key is below
         * the sentinel, so clamping does not change the answer.
         */
        if (key == SENTINEL)
            key = SENTINEL - 1;
        auto p = Base::search(key);
        *lo = p.lo;
        *hi = p.hi;
    }

    void info(PgmModelInfo *out) const override {
        out->n = this->n;
        out->first_key = this->first_key;
        out->epsilon = (uint32_t) E;
        out->n_segments = (uint32_t) this->segments.size();
        out->n_levels = (uint32_t) this->levels_offsets.size();
        out->leaf_segments = (uint32_t) this->segments_count();
        out->size_in_bytes = this->size_in_bytes();
    }

    void export_to(PgmSegment *segs, uint32_t *levels) const override {
        std::memcpy(segs, this->segments.data(), this->segments.size() * sizeof(Seg));
        for (size_t i = 0; i < this->levels_offsets.size(); i++)
            levels[i] = (uint32_t) this->levels_offsets[i];
    }
};

/*
 * Structural checks that bound every array access search() can make:
 * each level is non-empty, sorted, and ends with the sentinel segment (which
 * stops the library's linear scans), and every intercept stays within the
 * level below (which bounds the positions it computes).
 */
bool validate_loaded(uint64_t n, int64_t first_key, const PgmSegment *segs, size_t nsegs,
                     const uint32_t *levels, size_t nlevels) {
    if (n == 0 || first_key == SENTINEL || nsegs == 0 || nlevels < 2)
        return false;
    if (levels[0] != 0 || levels[nlevels - 1] != nsegs)
        return false;
    if (segs[0].key != first_key)
        return false;
    for (size_t l = 0; l + 1 < nlevels; l++) {
        size_t begin = levels[l], end = levels[l + 1];
        if (end < begin + 2)    /* at least one real segment + sentinel */
            return false;
        uint64_t below = l == 0 ? n : levels[l] - levels[l - 1];
        for (size_t i = begin; i < end; i++) {
            const PgmSegment &s = segs[i];
            bool last = i + 1 == end;
            if ((s.key == SENTINEL) != last)
                return false;
            if (i > begin && s.key < segs[i - 1].key)
                return false;
            if (!std::isfinite(s.slope) || s.slope < 0 || s.intercept > below)
                return false;
        }
    }
    return true;
}

template<size_t E>
PgmModel *build_e(const int64_t *keys, size_t n) { return new Model<E>(keys, n); }

template<size_t E>
PgmModel *load_e(uint64_t n, int64_t fk, const PgmSegment *s, size_t ns,
                 const uint32_t *l, size_t nl) {
    return new Model<E>(n, fk, s, ns, l, nl);
}

/* Runs f, mapping any exception to an error code. */
template<typename F>
int guarded(F f) noexcept {
    try {
        f();
        return PGM_OK;
    } catch (const std::bad_alloc &) {
        return PGM_ERR_NOMEM;
    } catch (...) {
        return PGM_ERR_INTERNAL;
    }
}

}  // namespace

extern "C" {

int pgm_epsilon_supported(int epsilon) noexcept {
    switch (epsilon) {
    case 16: case 32: case 64: case 128: case 256:
        return 1;
    default:
        return 0;
    }
}

int pgm_model_build(int epsilon, const int64_t *keys, size_t n, PgmModel **out) noexcept {
    *out = nullptr;
    if (!pgm_epsilon_supported(epsilon) || keys == nullptr || n == 0 || n > UINT32_MAX)
        return PGM_ERR_ARG;
    for (size_t i = 1; i < n; i++)
        if (keys[i] <= keys[i - 1])
            return PGM_ERR_ARG;
    if (keys[n - 1] == SENTINEL)
        return PGM_ERR_ARG;

    return guarded([&] {
        switch (epsilon) {
        case 16:  *out = build_e<16>(keys, n); break;
        case 32:  *out = build_e<32>(keys, n); break;
        case 64:  *out = build_e<64>(keys, n); break;
        case 128: *out = build_e<128>(keys, n); break;
        case 256: *out = build_e<256>(keys, n); break;
        }
    });
}

int pgm_model_load(int epsilon, uint64_t n, int64_t first_key,
                   const PgmSegment *segments, size_t n_segments,
                   const uint32_t *levels, size_t n_levels, PgmModel **out) noexcept {
    *out = nullptr;
    if (!pgm_epsilon_supported(epsilon))
        return PGM_ERR_ARG;
    if (segments == nullptr || levels == nullptr ||
        !validate_loaded(n, first_key, segments, n_segments, levels, n_levels))
        return PGM_ERR_CORRUPT;

    return guarded([&] {
        switch (epsilon) {
        case 16:  *out = load_e<16>(n, first_key, segments, n_segments, levels, n_levels); break;
        case 32:  *out = load_e<32>(n, first_key, segments, n_segments, levels, n_levels); break;
        case 64:  *out = load_e<64>(n, first_key, segments, n_segments, levels, n_levels); break;
        case 128: *out = load_e<128>(n, first_key, segments, n_segments, levels, n_levels); break;
        case 256: *out = load_e<256>(n, first_key, segments, n_segments, levels, n_levels); break;
        }
    });
}

void pgm_model_info(const PgmModel *m, PgmModelInfo *info) noexcept {
    m->info(info);
}

void pgm_model_export(const PgmModel *m, PgmSegment *segments, uint32_t *levels) noexcept {
    m->export_to(segments, levels);
}

void pgm_model_search(const PgmModel *m, int64_t key, size_t *lo, size_t *hi) noexcept {
    m->search(key, lo, hi);
}

void pgm_model_free(PgmModel *m) noexcept {
    delete m;
}

const char *pgm_model_strerror(int code) noexcept {
    switch (code) {
    case PGM_OK:           return "success";
    case PGM_ERR_ARG:      return "invalid argument (epsilon, or keys not strictly increasing)";
    case PGM_ERR_NOMEM:    return "out of memory";
    case PGM_ERR_CORRUPT:  return "stored PGM model failed validation";
    case PGM_ERR_INTERNAL: return "internal error in PGM library";
    default:               return "unknown error";
    }
}

}  // extern "C"
