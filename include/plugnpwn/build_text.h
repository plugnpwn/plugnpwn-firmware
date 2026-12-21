/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef PLUGNPWN_BUILD_TEXT_H_
#define PLUGNPWN_BUILD_TEXT_H_

#include <zephyr/app_version.h>
#include <zephyr/sys/util.h>

/**
 * @brief The text that names a build.
 *
 * Where the build has a build version, the text is that version, by default
 * the commit that was built as "git describe" in the application's directory
 * names it. Where the build version is empty, as in a build outside a git
 * repository, the text is the version string of the application's VERSION
 * file.
 *
 * An application that includes this header needs a VERSION file: Zephyr
 * generates <zephyr/app_version.h> only for an application that has one.
 */
#if defined(APP_BUILD_VERSION) && !IS_EMPTY(APP_BUILD_VERSION)
#define PNP_BUILD_TEXT STRINGIFY(APP_BUILD_VERSION)
#else
#define PNP_BUILD_TEXT APP_VERSION_STRING
#endif

#endif /* PLUGNPWN_BUILD_TEXT_H_ */
