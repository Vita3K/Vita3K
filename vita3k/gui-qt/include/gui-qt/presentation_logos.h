// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <gui-qt/firmware_startup.h>

// Supplemental artwork is separate from the decoded firmware coldboot resource.
firmware_startup::Graphics load_presentation(const QString &firmware_root, const QString &logo_directory);
