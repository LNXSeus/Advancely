// Copyright (c) 2026 LNXSeus. All Rights Reserved.
//
// This project is proprietary software. You are granted a license to use the software as-is.
// You may not copy, distribute, modify, reverse-engineer, maintain a fork, or use this software
// or its source code in any way without the express written permission of the copyright holder.
//
// Created by Linus on 09.12.2026.
//

#ifndef CALC_STATS_H
#define CALC_STATS_H

#include <cstddef>
#include <cstdint>

#define CALC_MAX_INGREDIENTS 26

/**
 * @brief Checks a Calculated Stat formula without evaluating it.
 * Supports + - * /, parentheses, unary minus and decimal numbers. Ingredients are the letters A-Z;
 * bit n of known_mask marks letter 'A' + n as an existing ingredient.
 * @param err Receives a short message for the first problem found (may be nullptr).
 * @return true if the formula is valid.
 */
bool calc_formula_check(const char *formula, uint32_t known_mask, char *err, size_t err_size);

/**
 * @brief Evaluates a formula with full precision. values holds one value per letter (A = index 0).
 * A division by zero counts as 0. An invalid formula gives 0.
 */
double calc_formula_evaluate(const char *formula, const double *values, uint32_t known_mask);

/**
 * @brief Turns a formula result into the stat's progress: rounded to the nearest whole number,
 * and clamped at 0 unless negative results are allowed.
 */
int calc_result_to_progress(double value, bool allow_negative);

#endif //CALC_STATS_H
