#include "prism_percentile.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <vector>

namespace {

/* DuckDB runs these callbacks on its own threads. Track allocated capacity
 * across all queries in this worker, including transient merge allocations. */
std::atomic<size_t> budget;
std::atomic<size_t> allocated;

struct BudgetExceeded : std::bad_alloc {
    const char *what() const noexcept override {
        return "pg_prism percentile memory budget exceeded";
    }
};

template <typename T>
struct BudgetAllocator {
    using value_type = T;

    BudgetAllocator() = default;
    template <typename U> BudgetAllocator(const BudgetAllocator<U> &) {}

    T *allocate(size_t count) {
        if (count > std::numeric_limits<size_t>::max() / sizeof(T))
            throw BudgetExceeded();
        size_t bytes = count * sizeof(T);
        size_t used = allocated.load(std::memory_order_relaxed);
        do {
            size_t limit = budget.load(std::memory_order_relaxed);
            if (used > limit || bytes > limit - used)
                throw BudgetExceeded();
        } while (!allocated.compare_exchange_weak(used, used + bytes, std::memory_order_relaxed));

        try {
            return std::allocator<T>().allocate(count);
        } catch (...) {
            allocated.fetch_sub(bytes, std::memory_order_relaxed);
            throw;
        }
    }

    void deallocate(T *ptr, size_t count) noexcept {
        std::allocator<T>().deallocate(ptr, count);
        allocated.fetch_sub(count * sizeof(T), std::memory_order_relaxed);
    }

    template <typename U> bool operator==(const BudgetAllocator<U> &) const { return true; }
    template <typename U> bool operator!=(const BudgetAllocator<U> &) const { return false; }
};

struct Rank {
    double fraction;
    size_t index;
    size_t position;
};

template <typename Raw>
struct State {
    std::vector<Raw, BudgetAllocator<Raw>> values;
    std::vector<Rank, BudgetAllocator<Rank>> ranks;
    double fraction = 0;
    size_t length = 0;
    bool descending = false;
    bool initialized = false;
};

template <typename Raw>
State<Raw> &state(duckdb_aggregate_state ptr) {
    return *reinterpret_cast<State<Raw> *>(ptr);
}

bool valid_row(uint64_t *validity, idx_t index) {
    return !validity || duckdb_validity_row_is_valid(validity, index);
}

void check_fraction(double fraction) {
    if (!(fraction >= 0 && fraction <= 1))
        throw std::invalid_argument("percentile fraction is not between zero and one");
}

template <typename Raw, typename Input, bool Array>
void append_values(duckdb_data_chunk input, duckdb_aggregate_state *states) {
    auto values = duckdb_data_chunk_get_vector(input, 0);
    auto fractions = duckdb_data_chunk_get_vector(input, 1);
    auto directions = duckdb_data_chunk_get_vector(input, 2);
    const auto *data = static_cast<const Input *>(duckdb_vector_get_data(values));
    const auto *desc = static_cast<const bool *>(duckdb_vector_get_data(directions));
    auto *value_valid = duckdb_vector_get_validity(values);
    auto *fraction_valid = duckdb_vector_get_validity(fractions);
    auto *direction_valid = duckdb_vector_get_validity(directions);
    const double *points;
    const duckdb_list_entry *lists = nullptr;
    uint64_t *points_valid = nullptr;

    if constexpr (Array) {
        auto child = duckdb_list_vector_get_child(fractions);
        lists = static_cast<const duckdb_list_entry *>(duckdb_vector_get_data(fractions));
        points = static_cast<const double *>(duckdb_vector_get_data(child));
        points_valid = duckdb_vector_get_validity(child);
    } else {
        points = static_cast<const double *>(duckdb_vector_get_data(fractions));
    }

    auto rows = duckdb_data_chunk_get_size(input);
    for (idx_t i = 0; i < rows; ++i) {
        if (!valid_row(value_valid, i) || !valid_row(fraction_valid, i) || !valid_row(direction_valid, i))
            continue;
        auto &group = state<Raw>(states[i]);
        if (!group.initialized) {
            /* The deparser supplies the same fractions and direction for
             * every row of this aggregate. Read them once per partial state. */
            group.descending = desc[i];
            if constexpr (Array) {
                auto list = lists[i];
                group.length = list.length;
                group.ranks.reserve(list.length);
                for (idx_t j = 0; j < list.length; ++j) {
                    if (valid_row(points_valid, list.offset + j)) {
                        double p = points[list.offset + j];
                        check_fraction(p);
                        group.ranks.push_back({p, j, 0});
                    }
                }
            } else {
                group.fraction = points[i];
                check_fraction(group.fraction);
            }
            group.initialized = true;
        }
        if constexpr (Array) {
            if (group.ranks.empty())
                continue;
        }
        group.values.push_back(data[i]);
    }
}

template <typename Raw, bool Array>
void update(duckdb_function_info info, duckdb_data_chunk input, duckdb_aggregate_state *states) {
    auto type = duckdb_vector_get_column_type(duckdb_data_chunk_get_vector(input, 0));
    auto physical = duckdb_get_type_id(type);
    if (physical == DUCKDB_TYPE_DECIMAL)
        physical = duckdb_decimal_internal_type(type);
    duckdb_destroy_logical_type(&type);

    try {
        if constexpr (std::is_same_v<Raw, duckdb_hugeint>) {
            if (physical != DUCKDB_TYPE_HUGEINT)
                throw std::invalid_argument("pg_prism percentile requires a wide decimal");
            append_values<Raw, Raw, Array>(input, states);
        } else {
            switch (physical) {
                case DUCKDB_TYPE_SMALLINT: append_values<Raw, int16_t, Array>(input, states); break;
                case DUCKDB_TYPE_INTEGER: append_values<Raw, int32_t, Array>(input, states); break;
                case DUCKDB_TYPE_BIGINT: append_values<Raw, int64_t, Array>(input, states); break;
                default: throw std::invalid_argument("pg_prism percentile requires an integer or decimal");
            }
        }
    } catch (const std::exception &error) {
        duckdb_aggregate_function_set_error(info, error.what());
    }
}

template <typename Raw>
void combine(duckdb_function_info info, duckdb_aggregate_state *from, duckdb_aggregate_state *to, idx_t rows) {
    try {
        for (idx_t i = 0; i < rows; ++i) {
            const auto &source = state<Raw>(from[i]);
            auto &target = state<Raw>(to[i]);
            if (!source.initialized)
                continue;
            if (!target.initialized) {
                target.fraction = source.fraction;
                target.descending = source.descending;
                target.length = source.length;
                target.ranks = source.ranks;
                target.initialized = true;
            }
            target.values.insert(target.values.end(), source.values.begin(), source.values.end());
        }
    } catch (const std::exception &error) {
        duckdb_aggregate_function_set_error(info, error.what());
    }
}

template <typename Raw>
bool less(Raw left, Raw right) {
    if constexpr (std::is_same_v<Raw, duckdb_hugeint>)
        return left.upper == right.upper ? left.lower < right.lower : left.upper < right.upper;
    else
        return left < right;
}

size_t position(double fraction, size_t count, bool descending) {
    size_t rank = static_cast<size_t>(std::max(1.0, std::ceil(fraction * static_cast<double>(count))));
    return descending ? count - rank : rank - 1;
}

template <typename Raw, typename Result>
void select_ranks(State<Raw> &group, Result *result, uint64_t *validity, idx_t offset) {
    for (idx_t i = 0; i < group.length; ++i)
        duckdb_validity_set_row_invalid(validity, offset + i);
    for (auto &rank : group.ranks)
        rank.position = position(rank.fraction, group.values.size(), group.descending);
    std::sort(group.ranks.begin(), group.ranks.end(),
              [](const Rank &a, const Rank &b) { return a.position < b.position; });

    auto select = [&](auto &self, size_t first, size_t last, auto begin, auto end) -> void {
        if (first == last)
            return;
        // A few ascending ranks reuse the remaining suffix. Split longer
        // lists around their median rank to keep subsequent ranges small.
        size_t middle = group.ranks.size() <= 3 ? first : first + (last - first) / 2;
        size_t index = group.ranks[middle].position;
        auto pivot = group.values.begin() + index;
        std::nth_element(begin, pivot, end, less<Raw>);
        size_t lower = middle;
        size_t upper = middle + 1;
        while (lower > first && group.ranks[lower - 1].position == index)
            --lower;
        while (upper < last && group.ranks[upper].position == index)
            ++upper;
        for (size_t i = lower; i < upper; ++i) {
            size_t at = offset + group.ranks[i].index;
            duckdb_validity_set_row_valid(validity, at);
            result[at] = static_cast<Result>(*pivot);
        }
        self(self, first, lower, begin, pivot);
        self(self, upper, last, pivot + 1, end);
    };
    select(select, 0, group.ranks.size(), group.values.begin(), group.values.end());
}

template <typename Raw, typename Result>
void finalize_scalar(duckdb_function_info, duckdb_aggregate_state *states, duckdb_vector result,
                     idx_t rows, idx_t offset) {
    auto *data = static_cast<Result *>(duckdb_vector_get_data(result));
    duckdb_vector_ensure_validity_writable(result);
    auto *validity = duckdb_vector_get_validity(result);
    for (idx_t i = 0; i < rows; ++i) {
        auto &group = state<Raw>(states[i]);
        if (group.values.empty()) {
            duckdb_validity_set_row_invalid(validity, offset + i);
            continue;
        }
        auto pivot = group.values.begin() + position(group.fraction, group.values.size(), group.descending);
        std::nth_element(group.values.begin(), pivot, group.values.end(), less<Raw>);
        data[offset + i] = static_cast<Result>(*pivot);
    }
}

template <typename Raw, typename Result>
void finalize_continuous(duckdb_function_info, duckdb_aggregate_state *states, duckdb_vector result,
                         idx_t rows, idx_t offset) {
    auto *first = static_cast<Result *>(duckdb_vector_get_data(duckdb_struct_vector_get_child(result, 0)));
    auto *last = static_cast<Result *>(duckdb_vector_get_data(duckdb_struct_vector_get_child(result, 1)));
    auto *counts = static_cast<int64_t *>(duckdb_vector_get_data(duckdb_struct_vector_get_child(result, 2)));
    auto *fractions = static_cast<double *>(duckdb_vector_get_data(duckdb_struct_vector_get_child(result, 3)));
    duckdb_vector_ensure_validity_writable(result);
    auto *validity = duckdb_vector_get_validity(result);
    for (idx_t i = 0; i < rows; ++i) {
        auto &group = state<Raw>(states[i]);
        const size_t count = group.values.size();
        if (!count) {
            duckdb_validity_set_row_invalid(validity, offset + i);
            continue;
        }
        double where = group.fraction * static_cast<double>(count - 1);
        size_t index = static_cast<size_t>(where);
        auto begin = group.values.begin();
        auto end = group.values.end();
        auto pivot = begin + (group.descending ? count - 1 - index : index);
        std::nth_element(begin, pivot, end, less<Raw>);
        auto adjacent = pivot;
        if (where != static_cast<double>(index))
            adjacent = group.descending ? std::max_element(begin, pivot, less<Raw>) :
                std::min_element(pivot + 1, end, less<Raw>);
        first[offset + i] = static_cast<Result>(*pivot);
        last[offset + i] = static_cast<Result>(*adjacent);
        counts[offset + i] = static_cast<int64_t>(count);
        fractions[offset + i] = group.fraction;
    }
}

template <typename Raw, typename Result>
void finalize_array(duckdb_function_info info, duckdb_aggregate_state *states, duckdb_vector result,
                    idx_t rows, idx_t offset) {
    auto start = duckdb_list_vector_get_size(result);
    auto end = start;
    for (idx_t i = 0; i < rows; ++i) {
        size_t length = state<Raw>(states[i]).length;
        if (length > std::numeric_limits<idx_t>::max() - end) {
            duckdb_aggregate_function_set_error(info, "pg_prism percentile result is too large");
            return;
        }
        end += length;
    }
    if (duckdb_list_vector_reserve(result, end) != DuckDBSuccess ||
        duckdb_list_vector_set_size(result, end) != DuckDBSuccess) {
        duckdb_aggregate_function_set_error(info, "could not allocate pg_prism percentile result");
        return;
    }
    auto *entries = static_cast<duckdb_list_entry *>(duckdb_vector_get_data(result));
    auto child = duckdb_list_vector_get_child(result);
    auto *data = static_cast<Result *>(duckdb_vector_get_data(child));
    duckdb_vector_ensure_validity_writable(result);
    duckdb_vector_ensure_validity_writable(child);
    auto *validity = duckdb_vector_get_validity(result);
    auto *child_validity = duckdb_vector_get_validity(child);
    for (idx_t i = 0; i < rows; ++i) {
        auto &group = state<Raw>(states[i]);
        entries[offset + i] = {start, group.length};
        if (!group.initialized)
            duckdb_validity_set_row_invalid(validity, offset + i);
        else
            select_ranks(group, data, child_validity, start);
        start += group.length;
    }
}

template <typename Raw, typename Result, bool Array, bool Continuous = false>
bool add_overload(duckdb_aggregate_function_set set, const char *name, duckdb_logical_type result) {
    auto fn = duckdb_create_aggregate_function();
    auto any = duckdb_create_logical_type(DUCKDB_TYPE_ANY);
    auto fraction = duckdb_create_logical_type(DUCKDB_TYPE_DOUBLE);
    auto boolean = duckdb_create_logical_type(DUCKDB_TYPE_BOOLEAN);
    auto fractions = Array ? duckdb_create_list_type(fraction) : fraction;
    auto output = result;
    if constexpr (Continuous) {
        auto count = duckdb_create_logical_type(DUCKDB_TYPE_BIGINT);
        duckdb_logical_type types[] = {result, result, count, fraction};
        const char *names[] = {"prism_first", "prism_last", "prism_count", "prism_fraction"};
        output = duckdb_create_struct_type(types, names, 4);
        duckdb_destroy_logical_type(&count);
    } else if constexpr (Array) {
        output = duckdb_create_list_type(result);
    }
    duckdb_aggregate_function_set_name(fn, name);
    duckdb_aggregate_function_add_parameter(fn, any);
    duckdb_aggregate_function_add_parameter(fn, fractions);
    duckdb_aggregate_function_add_parameter(fn, boolean);
    duckdb_aggregate_function_set_return_type(fn, output);
    duckdb_aggregate_function_set_functions(fn, [](duckdb_function_info) -> idx_t { return sizeof(State<Raw>); },
        [](duckdb_function_info, duckdb_aggregate_state ptr) { new (ptr) State<Raw>(); },
        update<Raw, Array>, combine<Raw>, Continuous ? finalize_continuous<Raw, Result> :
            Array ? finalize_array<Raw, Result> : finalize_scalar<Raw, Result>);
    duckdb_aggregate_function_set_destructor(fn, [](duckdb_aggregate_state *states, idx_t rows) {
        for (idx_t i = 0; i < rows; ++i)
            state<Raw>(states[i]).~State<Raw>();
    });
    bool ok = duckdb_add_aggregate_function_to_set(set, fn) == DuckDBSuccess;
    if constexpr (Array || Continuous)
        duckdb_destroy_logical_type(&output);
    if constexpr (Array)
        duckdb_destroy_logical_type(&fractions);
    duckdb_destroy_logical_type(&any);
    duckdb_destroy_logical_type(&fraction);
    duckdb_destroy_logical_type(&boolean);
    duckdb_destroy_aggregate_function(&fn);
    return ok;
}

template <typename Raw, typename Result>
bool register_type(duckdb_connection connection, const char *suffix, duckdb_logical_type type) {
    char name[64];

    std::snprintf(name, sizeof(name), "prism_pg_discrete_%s", suffix);
    auto set = duckdb_create_aggregate_function_set(name);
    bool ok = add_overload<Raw, Result, false>(set, name, type) &&
              add_overload<Raw, Result, true>(set, name, type) &&
              duckdb_register_aggregate_function_set(connection, set) == DuckDBSuccess;
    duckdb_destroy_aggregate_function_set(&set);
    if (ok) {
        std::snprintf(name, sizeof(name), "prism_pg_continuous_%s", suffix);
        set = duckdb_create_aggregate_function_set(name);
        ok = add_overload<Raw, Result, false, true>(set, name, type) &&
            duckdb_register_aggregate_function_set(connection, set) == DuckDBSuccess;
        duckdb_destroy_aggregate_function_set(&set);
    }
    duckdb_destroy_logical_type(&type);
    return ok;
}

} // namespace

void prism_set_percentile_budget(int megabytes) {
    budget.store(static_cast<size_t>(megabytes) * 1024 * 1024, std::memory_order_relaxed);
}

bool prism_register_percentiles(duckdb_connection connection) {
    if (!register_type<int64_t, int16_t>(connection, "int2",
                                         duckdb_create_logical_type(DUCKDB_TYPE_SMALLINT)) ||
        !register_type<int64_t, int32_t>(connection, "int4",
                                         duckdb_create_logical_type(DUCKDB_TYPE_INTEGER)) ||
        !register_type<int64_t, int64_t>(connection, "int8",
                                         duckdb_create_logical_type(DUCKDB_TYPE_BIGINT)))
        return false;
    for (int scale = 0; scale <= 38; ++scale) {
        char name[48];
        if (scale <= 18) {
            std::snprintf(name, sizeof(name), "decimal18_%d", scale);
            if (!register_type<int64_t, int64_t>(connection, name, duckdb_create_decimal_type(18, scale)))
                return false;
        }
        std::snprintf(name, sizeof(name), "decimal38_%d", scale);
        if (!register_type<duckdb_hugeint, duckdb_hugeint>(connection, name, duckdb_create_decimal_type(38, scale)))
            return false;
    }
    return true;
}
