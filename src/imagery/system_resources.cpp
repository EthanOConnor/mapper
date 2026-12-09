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

#include "system_resources.h"

#include <algorithm>

#include <QDir>
#include <QFileInfo>
#include <QStorageInfo>
#include <QString>

#if defined(Q_OS_WIN)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#elif defined(Q_OS_DARWIN)
#  include <sys/sysctl.h>
#  include <sys/types.h>
#else
#  include <unistd.h>
#endif

namespace OpenOrienteering::imagery {

namespace {

constexpr qint64 MiB = qint64(1) << 20;
constexpr qint64 GiB = qint64(1) << 30;

}  // namespace

qint64 physicalMemoryBytes()
{
#if defined(Q_OS_WIN)
	MEMORYSTATUSEX status = {};
	status.dwLength = sizeof(status);
	if (GlobalMemoryStatusEx(&status))
		return qint64(status.ullTotalPhys);
	return 0;
#elif defined(Q_OS_DARWIN)
	quint64 bytes = 0;
	auto size = sizeof(bytes);
	if (sysctlbyname("hw.memsize", &bytes, &size, nullptr, 0) == 0)
		return qint64(bytes);
	return 0;
#else
	auto const pages = sysconf(_SC_PHYS_PAGES);
	auto const page_size = sysconf(_SC_PAGE_SIZE);
	if (pages > 0 && page_size > 0)
		return qint64(pages) * qint64(page_size);
	return 0;
#endif
}

qint64 retainedImageryMemoryBudget()
{
#if defined(Q_OS_ANDROID)
	return 128 * MiB;
#elif defined(Q_OS_IOS)
	return 512 * MiB;
#else
	static auto const budget = [] {
		auto const physical = physicalMemoryBytes();
		if (physical <= 0)
			return 512 * MiB;
		return std::clamp(physical / 5, 512 * MiB, 3 * GiB);
	}();
	return budget;
#endif
}

qint64 imageryDiskCacheBudget(const QString& directory)
{
#if defined(Q_OS_ANDROID)
	Q_UNUSED(directory)
	return 128 * MiB;
#elif defined(Q_OS_IOS)
	Q_UNUSED(directory)
	return 512 * MiB;
#else
	// The cache directory may not exist yet: measure the nearest ancestor.
	auto path = QDir(directory).absolutePath();
	while (!QFileInfo::exists(path))
	{
		auto const parent = QFileInfo(path).absolutePath();
		if (parent == path)
			break;
		path = parent;
	}
	QStorageInfo const storage(path);
	if (!storage.isValid() || storage.bytesAvailable() <= 0)
		return 512 * MiB;
	return std::clamp(storage.bytesAvailable() / 4, 512 * MiB, 6 * GiB);
#endif
}

}  // namespace OpenOrienteering::imagery
