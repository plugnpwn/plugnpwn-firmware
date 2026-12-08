/*
 * Copyright (c) 2021, Legrand North America, LLC.
 * Modifications Copyright (c) 2026 Anastasios Kaltakis
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <plugnpwn/lib/custom.h>

int custom_get_value(int val)
{
	return (val != 0) ? val : CONFIG_CUSTOM_GET_VALUE_DEFAULT;
}
