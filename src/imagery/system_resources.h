/*
 *    Copyright 2026 Ethan O'Connor
 *
 *    This file is part of OpenOrienteering.
 *
 *    OpenOrienteering is free software: you can redistribute it and/or modify
 *    it under the terms of the GNU General Public License as published by
 *    the Free Software Foundation, either version 3 of the License, or
 *    (at your option) any later version.
 */

#ifndef OPENORIENTEERING_IMAGERY_SYSTEM_RESOURCES_H
#define OPENORIENTEERING_IMAGERY_SYSTEM_RESOURCES_H

#include <QtGlobal>

class QString;

namespace OpenOrienteering::imagery {

/** Installed physical memory in bytes, or 0 if it cannot be determined. */
qint64 physicalMemoryBytes();

/**
 * Memory for decoded online imagery shared by all templates.
 *
 * On desktop systems a fifth of physical memory, between 512 MiB and 3 GiB
 * (512 MiB if the memory size is unknown). Mobile systems keep fixed,
 * smaller budgets.
 */
qint64 retainedImageryMemoryBudget();

/**
 * Size limit for the online imagery HTTP disk cache in @p directory.
 *
 * On desktop systems 6 GiB, reduced to a quarter of the space available on
 * that volume, but not below 512 MiB. Mobile systems keep fixed budgets.
 */
qint64 imageryDiskCacheBudget(const QString& directory);

}  // namespace OpenOrienteering::imagery

#endif
