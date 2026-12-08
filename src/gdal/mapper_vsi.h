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

#ifndef OPENORIENTEERING_MAPPER_VSI_H
#define OPENORIENTEERING_MAPPER_VSI_H

#include <atomic>
#include <functional>
#include <memory>

#include <QByteArray>
#include <QString>
#include <QUrl>

class QObject;

namespace OpenOrienteering {

namespace imagery {
class TileNetworkManager;
}

/**
 * The `/vsimapper/` GDAL virtual filesystem: remote files read through
 * Mapper's own network stack.
 *
 * GDAL drivers (GTiff for cloud-optimized GeoTIFF, FlatGeobuf for vector
 * layers) read remote files as if local. Every byte comes from HTTP range
 * requests submitted to imagery::TileNetworkManager, so imagery network
 * policy (offline mode, private-origin approval, the Map Studio bearer
 * credential for its exact origin, redirect and size limits) applies exactly
 * as for tile sources. GDAL's own curl is never involved.
 *
 * Path format (stored in map files, so it is permanent):
 *
 *     /vsimapper/<scheme>/<authority><path>[?<query>]
 *
 * e.g. `/vsimapper/https/maps.example.org/api/v2/templates/7/<token>/cog.tif`
 * for `https://maps.example.org/api/v2/templates/7/<token>/cog.tif`. The
 * scheme is a path segment so the path never contains "//", which file-path
 * normalization would collapse. Credentials never appear in paths: the
 * manager attaches the bearer token per origin.
 *
 * Reads are served in 64 KiB blocks. Opening a file fetches its first
 * 256 KiB (the COG header and IFDs, or the FlatGeobuf header and index top),
 * which stays pinned in memory. Missing contiguous blocks are fetched with
 * one range request each; concurrent readers of the same block share one
 * request. Blocks are kept in a memory LRU and in the manager's disk cache
 * under (URL, validator, block index), where the validator is the ETag (the
 * Map Studio token), else Last-Modified, else the size. A changed or rebuilt
 * file therefore never mixes with old blocks. Offline, a file opens from
 * the last validator recorded for its URL.
 *
 * Range requests after the opening read carry If-Range with the opened
 * (strong) ETag. When the server answers 200 or a different ETag, the file
 * was replaced: its memory blocks are dropped, and reads and opens fail
 * until every handle of the old file is closed. The next open then starts
 * afresh and picks up the new file.
 *
 * stat() never touches the network.
 *
 * Reads block the calling thread, which may be the application thread.
 * They never wait for any event loop other than the manager's network
 * thread (see TileNetworkManager::submitDirect()), so they cannot deadlock.
 * Waits end early when a CancellationScope on the calling thread reports
 * cancellation, when the manager shuts down, or at a deadline (20 s on the
 * application thread, 90 s elsewhere).
 */
namespace MapperVsi {

/** "/vsimapper/" */
const char* prefix();

/** True for paths handled by this filesystem. */
bool isMapperVsiPath(const QString& path);

/** The GDAL path for an HTTP(S) URL, or an empty string if not allowed. */
QString pathForUrl(const QUrl& url);

/** The URL for a /vsimapper/ path, or an invalid URL. */
QUrl urlForPath(const QString& path);

/**
 * Installs the filesystem in GDAL (once) and routes it to network.
 *
 * Rebinding to another manager is allowed (tests). The binding is dropped
 * when the manager announces its shutdown; reads then fail.
 */
void install(imagery::TileNetworkManager& network);

/** The reason the last open on this thread failed, or empty. */
QString lastOpenError();

/** True when install() has bound a live network manager. */
bool isBound();

/**
 * Opens path and loads its header, blocking the calling thread.
 *
 * Use this from a worker before constructing a template on the application
 * thread, so that the template's own open does not block the UI.
 * Returns an empty string on success, otherwise an error message.
 */
QString prefetch(const QString& path, const std::function<bool()>& is_cancelled = {});

/**
 * Runs prefetch() on a pool thread and calls done on receiver's thread.
 *
 * Set *cancel to true to stop waiting.
 */
void prefetchAsync(
	const QString& path,
	QObject* receiver,
	std::function<void(const QString& error)> done,
	std::shared_ptr<std::atomic_bool> cancel = {});

/**
 * The number of failed reads on the calling thread so far.
 *
 * GDAL drivers often treat a failed read like the end of the data. Compare
 * this before and after a loop to tell the two apart.
 */
quint64 readFailures();

/** Forgets open-file state and memory blocks (not the disk cache). */
void discardMemoryState();

/** Counters for tests and diagnostics. */
struct Statistics
{
	qint64 range_requests = 0;
	qint64 bytes_received = 0;
	qint64 disk_cache_blocks = 0;
	qint64 memory_cache_hits = 0;
	qint64 cancelled_waits = 0;
};
Statistics statistics();

/**
 * Marks reads on the current thread as cancellable.
 *
 * While a scope is alive, blocking reads on this thread poll is_cancelled
 * and stop waiting when it returns true. The abandoned network request is
 * cancelled once no other reader waits for it.
 */
class CancellationScope
{
public:
	explicit CancellationScope(std::function<bool()> is_cancelled);
	~CancellationScope();

	CancellationScope(const CancellationScope&) = delete;
	CancellationScope& operator=(const CancellationScope&) = delete;

private:
	std::function<bool()> is_cancelled;
	const std::function<bool()>* previous = nullptr;
};

}  // namespace MapperVsi

}  // namespace OpenOrienteering

#endif
