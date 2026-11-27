#include "postgres.h"

#include "utils/numeric.h"

#include "prism_numeric.h"

#define DECIMAL_WIDTH 38
#define AVG_SCALE 24
#define SUM_DIGITS (DECIMAL_WIDTH + 1)
#define PG_NUMERIC_GROUP_DIGITS 4
#define PG_NUMERIC_GROUP_BASE 10000
#define DECIMAL_BLOCK_BASE UINT64CONST(1000000000)
#define DECIMAL_BLOCK_DIGITS 9

typedef struct DecimalSum
{
    uint8 digits[SUM_DIGITS]; /* Includes a leading zero below 1. */
    int length;
    int integral;
    bool negative;
} DecimalSum;

static uint32
take_decimal_block(duckdb_uhugeint *value)
{
    uint64 remainder = 0;
    uint32 words[4];

    if (value->upper == 0)
    {
        remainder = value->lower % DECIMAL_BLOCK_BASE;
        value->lower /= DECIMAL_BLOCK_BASE;
        return remainder;
    }
    words[0] = value->upper >> 32;
    words[1] = (uint32) value->upper;
    words[2] = value->lower >> 32;
    words[3] = (uint32) value->lower;
    for (int i = 0; i < lengthof(words); i++)
    {
        uint64 dividend = (remainder << 32) | words[i];

        words[i] = dividend / DECIMAL_BLOCK_BASE;
        remainder = dividend % DECIMAL_BLOCK_BASE;
    }
    value->upper = ((uint64) words[0] << 32) | words[1];
    value->lower = ((uint64) words[2] << 32) | words[3];
    return remainder;
}

static void
unpack_decimal_sum(duckdb_hugeint value, int scale, DecimalSum *sum)
{
    duckdb_uhugeint magnitude = {value.lower, (uint64) value.upper};
    int first = lengthof(sum->digits);
    bool more;

    sum->negative = value.upper < 0;
    if (sum->negative)
    {
        magnitude.lower = -magnitude.lower;
        magnitude.upper = ~magnitude.upper + (magnitude.lower == 0);
    }
    do
    {
        uint32 block = take_decimal_block(&magnitude);

        more = magnitude.lower != 0 || magnitude.upper != 0;
        for (int i = 0; block != 0 || (more && i < DECIMAL_BLOCK_DIGITS); i++)
        {
            sum->digits[--first] = block % 10;
            block /= 10;
        }
    } while (more);

    while ((int) lengthof(sum->digits) - first <= scale)
        sum->digits[--first] = 0;
    sum->length = lengthof(sum->digits) - first;
    sum->integral = sum->length - scale;
    memmove(sum->digits, sum->digits + first, sum->length);
}

/* Match PostgreSQL 19 select_div_scale() for a decimal SUM and BIGINT COUNT. */
static int
average_scale(const DecimalSum *sum, uint64 count)
{
    int count_weight = 0;
    int sum_weight = 0;
    int sum_group = 0;
    int first = 0;
    int quotient_weight;
    int scale;

    while (count >= PG_NUMERIC_GROUP_BASE)
    {
        count /= PG_NUMERIC_GROUP_BASE;
        count_weight++;
    }
    while (first < sum->length && sum->digits[first] == 0)
        first++;
    if (first < sum->length)
    {
        int exponent = sum->integral - first - 1;
        int group_end;

        sum_weight = exponent / PG_NUMERIC_GROUP_DIGITS;
        if (exponent < 0 && exponent % PG_NUMERIC_GROUP_DIGITS != 0)
            sum_weight--;
        group_end = sum->integral - sum_weight * PG_NUMERIC_GROUP_DIGITS;
        for (int i = first; i < group_end; i++)
            sum_group = 10 * sum_group + (i < sum->length ? sum->digits[i] : 0);
    }

    quotient_weight = sum_weight - count_weight - (sum_group <= (int) count);
    scale = Max(NUMERIC_MIN_SIG_DIGITS - quotient_weight * PG_NUMERIC_GROUP_DIGITS,
                sum->length - sum->integral);
    return Min(Max(scale, NUMERIC_MIN_DISPLAY_SCALE), NUMERIC_MAX_DISPLAY_SCALE);
}

static uint8
divide_digit(uint8 digit, uint64 count, uint64 *remainder)
{
    uint64 value = *remainder;

    if (value <= (PG_UINT64_MAX - digit) / 10)
    {
        uint64 next = value * 10 + digit;

        *remainder = next % count;
        return next / count;
    }
    else
    {
        uint8 quotient = 0;
        uint64 next = digit;

        /* The divisor is at most INT64_MAX. Accumulate modulo count to
         * avoid overflowing uint64 for exceptionally large divisors. */
        for (int i = 0; i < 10; i++)
        {
            next += value;
            if (next >= count)
            {
                next -= count;
                quotient++;
            }
        }
        *remainder = next;
        return quotient;
    }
}

static void
append_block(duckdb_uhugeint *value, uint32 base, uint32 block)
{
    uint64 low = (uint64) (uint32) value->lower * base + block;
    uint64 high = (value->lower >> 32) * base + (low >> 32);

    value->upper = value->upper * base + (high >> 32);
    value->lower = (high << 32) | (uint32) low;
}

static bool
divide_average(const DecimalSum *sum, uint64 count, duckdb_hugeint *result)
{
    uint8 quotient[SUM_DIGITS + 1 + NUMERIC_MAX_DISPLAY_SCALE];
    int integer_end = sum->integral + 1;
    int result_end = integer_end + average_scale(sum, count);
    int first = 0;
    int pos = 1;
    uint64 remainder = 0;
    duckdb_uhugeint magnitude = {0};
    uint8 rounding_digit;
    uint32 output_base = 1;
    uint32 output_block = 0;

    quotient[0] = 0; /* Reserve a digit in case rounding carries. */
    if (count <= PG_UINT64_MAX / DECIMAL_BLOCK_BASE)
        for (; pos + DECIMAL_BLOCK_DIGITS <= result_end; pos += DECIMAL_BLOCK_DIGITS)
        {
            uint32 block = 0;
            uint32 divided;
            uint64 value;

            if (pos > sum->length && remainder == 0)
                break;
            for (int i = pos; i < pos + DECIMAL_BLOCK_DIGITS; i++)
                block = block * 10 + (i <= sum->length ? sum->digits[i - 1] : 0);
            value = remainder * DECIMAL_BLOCK_BASE + block;
            divided = value / count;
            remainder = value % count;
            for (int i = pos + DECIMAL_BLOCK_DIGITS - 1; i >= pos; i--)
            {
                quotient[i] = divided % 10;
                divided /= 10;
            }
        }
    while (pos < result_end && (pos <= sum->length || remainder != 0))
    {
        quotient[pos] = divide_digit(pos <= sum->length ? sum->digits[pos - 1] : 0, count, &remainder);
        pos++;
    }
    memset(quotient + pos, 0, result_end - pos);
    rounding_digit = remainder != 0 ? divide_digit(0, count, &remainder) : 0;
    if (rounding_digit >= 5)
    {
        int i = result_end - 1;

        /* Round the magnitude and apply the sign at the end, as PG does. */
        while (quotient[i] == 9)
            quotient[i--] = 0;
        quotient[i]++;
    }

    while (first < integer_end && quotient[first] == 0)
        first++;
    if (integer_end - first > DECIMAL_WIDTH - AVG_SCALE)
        return false;
    for (int i = integer_end + AVG_SCALE; i < result_end; i++)
        if (quotient[i] != 0)
            return false;
    for (int i = first; i < integer_end + AVG_SCALE; i++)
    {
        output_base *= 10;
        output_block = 10 * output_block + (i < result_end ? quotient[i] : 0);
        if (output_base == DECIMAL_BLOCK_BASE)
        {
            append_block(&magnitude, output_base, output_block);
            output_base = 1;
            output_block = 0;
        }
    }
    if (output_base > 1)
        append_block(&magnitude, output_base, output_block);

    result->lower = sum->negative ? -magnitude.lower : magnitude.lower;
    result->upper = sum->negative ? -(int64) magnitude.upper - (magnitude.lower != 0) :
        (int64) magnitude.upper;
    return true;
}

/* DuckDB invokes these callbacks on its own threads. */
static void
numeric_average(duckdb_function_info info, duckdb_data_chunk input, duckdb_vector output)
{
    duckdb_vector sums = duckdb_data_chunk_get_vector(input, 0);
    duckdb_vector counts = duckdb_data_chunk_get_vector(input, 1);
    duckdb_logical_type type = duckdb_vector_get_column_type(sums);
    const duckdb_hugeint *sum_values = duckdb_vector_get_data(sums);
    const int64 *count_values = duckdb_vector_get_data(counts);
    uint64 *sum_validity = duckdb_vector_get_validity(sums);
    uint64 *count_validity = duckdb_vector_get_validity(counts);
    duckdb_hugeint *results = duckdb_vector_get_data(output);
    idx_t rows = duckdb_data_chunk_get_size(input);
    uint64 *validity;
    int scale = -1;

    /* SUM(DECIMAL(p,s)) returns DECIMAL(38,s) backed by a HUGEINT. */
    if (duckdb_get_type_id(type) == DUCKDB_TYPE_DECIMAL && duckdb_decimal_width(type) == DECIMAL_WIDTH)
        scale = duckdb_decimal_scale(type);
    duckdb_destroy_logical_type(&type);
    if (scale < 0 || scale > DECIMAL_WIDTH)
    {
        duckdb_scalar_function_set_error(info, "PostgreSQL numeric average requires a DECIMAL sum");
        return;
    }
    duckdb_vector_ensure_validity_writable(output);
    validity = duckdb_vector_get_validity(output);
    for (idx_t i = 0; i < rows; i++)
    {
        DecimalSum sum;

        if ((sum_validity && !duckdb_validity_row_is_valid(sum_validity, i)) ||
            (count_validity && !duckdb_validity_row_is_valid(count_validity, i)) ||
            count_values[i] == 0)
        {
            duckdb_validity_set_row_invalid(validity, i);
            continue;
        }
        unpack_decimal_sum(sum_values[i], scale, &sum);
        if (count_values[i] < 0 || !divide_average(&sum, count_values[i], &results[i]))
        {
            duckdb_scalar_function_set_error(info, "PostgreSQL numeric average does not fit the mirror decimal type");
            return;
        }
        duckdb_validity_set_row_valid(validity, i);
    }
}

void
prism_register_numeric_average(duckdb_connection connection)
{
    duckdb_scalar_function function = duckdb_create_scalar_function();
    duckdb_logical_type sum = duckdb_create_logical_type(DUCKDB_TYPE_ANY);
    duckdb_logical_type count = duckdb_create_logical_type(DUCKDB_TYPE_BIGINT);
    duckdb_logical_type result = duckdb_create_decimal_type(DECIMAL_WIDTH, AVG_SCALE);
    duckdb_state state;

    duckdb_scalar_function_set_name(function, "prism_pg_numeric_avg");
    duckdb_scalar_function_add_parameter(function, sum);
    duckdb_scalar_function_add_parameter(function, count);
    duckdb_scalar_function_set_return_type(function, result);
    duckdb_scalar_function_set_special_handling(function);
    duckdb_scalar_function_set_function(function, numeric_average);
    state = duckdb_register_scalar_function(connection, function);
    duckdb_destroy_logical_type(&result);
    duckdb_destroy_logical_type(&count);
    duckdb_destroy_logical_type(&sum);
    duckdb_destroy_scalar_function(&function);
    if (state == DuckDBError)
        elog(ERROR, "could not register the pg_prism numeric average");
}
