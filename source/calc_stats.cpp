// Copyright (c) 2026 LNXSeus. All Rights Reserved.
//
// This project is proprietary software. You are granted a license to use the software as-is.
// You may not copy, distribute, modify, reverse-engineer, maintain a fork, or use this software
// or its source code in any way without the express written permission of the copyright holder.
//
// Created by Linus on 09.12.2026.
//

#include "calc_stats.h"

#include <cctype>
#include <climits>
#include <cmath>
#include <cstdio>

namespace {
    const int CALC_MAX_DEPTH = 64;

    struct CalcParser {
        const char *start;
        const char *pos;
        const double *values;
        uint32_t known_mask;
        int depth;
        bool failed;
        char *err;
        size_t err_size;

        void fail(const char *message) {
            if (failed) return;
            failed = true;
            if (err && err_size > 0) {
                snprintf(err, err_size, "%s (character %d)", message, (int) (pos - start) + 1);
            }
        }

        void fail_char(const char *prefix) {
            char message[64];
            snprintf(message, sizeof(message), "%s \"%c\"", prefix, *pos);
            fail(message);
        }

        void skip_spaces() {
            while (*pos == ' ' || *pos == '\t') pos++;
        }

        // Two operators in a row ("A - + B") are a typo, never a sign: a sign is only allowed at the
        // very start or right after "(".
        bool operator_follows(char op) {
            skip_spaces();
            if (*pos != '+' && *pos != '-' && *pos != '*' && *pos != '/') return false;
            char message[64];
            snprintf(message, sizeof(message), "Missing value between \"%c\" and \"%c\"", op, *pos);
            fail(message);
            return true;
        }

        double number() {
            double value = 0.0;
            bool has_digits = false;
            while (isdigit((unsigned char) *pos)) {
                value = value * 10.0 + (*pos - '0');
                pos++;
                has_digits = true;
            }
            if (*pos == '.') {
                pos++;
                double scale = 0.1;
                while (isdigit((unsigned char) *pos)) {
                    value += (*pos - '0') * scale;
                    scale *= 0.1;
                    pos++;
                    has_digits = true;
                }
            }
            if (!has_digits) fail("Invalid number");
            return value;
        }

        double primary() {
            skip_spaces();
            const char c = *pos;
            if (c == '(') {
                if (++depth > CALC_MAX_DEPTH) {
                    fail("Too many nested brackets");
                    return 0.0;
                }
                pos++;
                double value = expression();
                skip_spaces();
                if (*pos == ')') {
                    pos++;
                } else if (!failed) {
                    fail("Missing \")\"");
                }
                depth--;
                return value;
            }
            if (isdigit((unsigned char) c) || c == '.') return number();
            if (isalpha((unsigned char) c)) {
                const int letter = toupper((unsigned char) c) - 'A';
                if (letter < 0 || letter >= CALC_MAX_INGREDIENTS || !(known_mask & (1u << letter))) {
                    char message[48];
                    snprintf(message, sizeof(message), "Unknown letter \"%c\"", toupper((unsigned char) c));
                    fail(message);
                    return 0.0;
                }
                pos++;
                return values ? values[letter] : 0.0;
            }
            if (c == '\0') {
                fail("Missing value at the end");
            } else if (c == ')') {
                fail("Unexpected \")\"");
            } else {
                fail_char("Unexpected character");
            }
            return 0.0;
        }

        double unary() {
            skip_spaces();
            if (*pos == '-' || *pos == '+') {
                const char sign = *pos;
                pos++;
                if (operator_follows(sign)) return 0.0;
                double value = primary();
                return (sign == '-') ? -value : value;
            }
            return primary();
        }

        double term() {
            double value = unary();
            while (!failed) {
                skip_spaces();
                const char op = *pos;
                if (op != '*' && op != '/') break;
                pos++;
                if (operator_follows(op)) break;
                double rhs = unary();
                if (op == '*') {
                    value *= rhs;
                } else {
                    value = (rhs == 0.0) ? 0.0 : value / rhs;
                }
            }
            return value;
        }

        double expression() {
            double value = term();
            while (!failed) {
                skip_spaces();
                const char op = *pos;
                if (op != '+' && op != '-') break;
                pos++;
                if (operator_follows(op)) break;
                double rhs = term();
                value = (op == '+') ? value + rhs : value - rhs;
            }
            return value;
        }

        double run() {
            skip_spaces();
            if (*pos == '\0') {
                fail("Formula is empty");
                return 0.0;
            }
            double value = expression();
            skip_spaces();
            if (!failed && *pos != '\0') {
                if (*pos == ')') {
                    fail("Unexpected \")\"");
                } else if (isalnum((unsigned char) *pos) || *pos == '(' || *pos == '.') {
                    fail_char("Missing operator before");
                } else {
                    fail_char("Unexpected character");
                }
            }
            return value;
        }
    };

    double calc_formula_run(const char *formula, const double *values, uint32_t known_mask, bool *ok,
                            char *err, size_t err_size) {
        if (err && err_size > 0) err[0] = '\0';
        CalcParser parser = {formula ? formula : "", formula ? formula : "", values, known_mask, 0, false, err,
                             err_size};
        double value = parser.run();
        *ok = !parser.failed;
        return parser.failed ? 0.0 : value;
    }
}

bool calc_formula_check(const char *formula, uint32_t known_mask, char *err, size_t err_size) {
    bool ok = false;
    calc_formula_run(formula, nullptr, known_mask, &ok, err, err_size);
    return ok;
}

double calc_formula_evaluate(const char *formula, const double *values, uint32_t known_mask) {
    bool ok = false;
    double value = calc_formula_run(formula, values, known_mask, &ok, nullptr, 0);
    return (ok && !std::isnan(value)) ? value : 0.0;
}

// Saturates instead of wrapping: a result past the int range (even infinity) stays at the limit.
int calc_result_to_progress(double value, bool allow_negative) {
    if (std::isnan(value)) return 0;
    if (!allow_negative && value < 0.0) return 0;
    double rounded = std::round(value);
    if (rounded > (double) INT_MAX) return INT_MAX;
    if (rounded < (double) INT_MIN) return INT_MIN;
    return (int) rounded;
}
