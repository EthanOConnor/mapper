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

#include "gdal/mapper_vsi.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <utility>
#include <vector>

#include <sys/stat.h>

#include <QCache>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDeadlineTimer>
#include <QHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaObject>
#include <QMutex>
#include <QMutexLocker>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QThread>
#include <QThreadPool>
#include <QVector>
#include <QWaitCondition>

#include <cpl_conv.h>
#include <cpl_error.h>
#include <cpl_vsi.h>

#include "imagery/tile_network_manager.h"


namespace OpenOrienteering {

namespace MapperVsi {

namespace {

using imagery::NetworkPayloadKind;
using imagery::TileNetworkManager;
using imagery::TileNetworkRequest;
using imagery::TileNetworkResult;
using imagery::TileRequestPriority;
using Outcome = TileNetworkResult::Outcome;
using Token = TileNetworkManager::Token;

constexpr char prefix_text[] = "/vsimapper/";
constexpr qint64 block_size = 64 * 1024;
/** Fetched and pinned on open: COG header, IFDs and tile index; FGB header. */
constexpr qint64 header_bytes = 256 * 1024;
constexpr qint64 max_run_blocks = (4 * 1024 * 1024) / block_size;
constexpr qint64 max_advise_bytes = 8 * 1024 * 1024;
constexpr int memory_cache_kib = 64 * 1024;
constexpr int wait_slice_ms = 50;

thread_local const std::function<bool()>* current_cancellation = nullptr;
thread_local QString last_open_error;
thread_local quint64 read_failures = 0;

/** Sequential reads closer than this to the previous one grow the readahead. */
constexpr qint64 sequential_gap = 4 * block_size;
constexpr qint64 max_readahead = 1024 * 1024;

QString tr(const char* text)
{
	return QCoreApplication::translate("OpenOrienteering::MapperVsi", text);
}

QByteArray hexSha256(const QByteArray& data)
{
	return QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex();
}

QDeadlineTimer defaultDeadline()
{
	auto const* application = QCoreApplication::instance();
	auto const on_application_thread =
		application && QThread::currentThread() == application->thread();
	return QDeadlineTimer(on_application_thread ? 20'000 : 90'000);
}

qint64 blockLength(qint64 file_size, qint64 block)
{
	return std::max<qint64>(0, std::min(block_size, file_size - block * block_size));
}

QByteArray memoryKey(const QByteArray& key_base, qint64 block)
{
	return key_base + '/' + QByteArray::number(block);
}

QUrl blockKey(const QByteArray& key_base, qint64 block)
{
	return QUrl(QStringLiteral("%1:block/%2/%3")
	            .arg(QLatin1String(TileNetworkManager::cache_blob_scheme),
	                 QString::fromLatin1(key_base))
	            .arg(block));
}

QUrl metaKey(const QByteArray& url_hash)
{
	return QUrl(QStringLiteral("%1:meta/%2")
	            .arg(QLatin1String(TileNetworkManager::cache_blob_scheme),
	                 QString::fromLatin1(url_hash)));
}

struct ContentRange
{
	qint64 first = -1;
	qint64 last = -1;
	qint64 total = -1;
};

std::optional<ContentRange> parseContentRange(const QByteArray& header)
{
	// bytes <first>-<last>/<total>
	auto const value = header.trimmed();
	if (!value.startsWith("bytes "))
		return std::nullopt;
	auto const slash = value.indexOf('/');
	auto const dash = value.indexOf('-');
	if (slash < 0 || dash < 0 || dash > slash)
		return std::nullopt;
	ContentRange range;
	bool ok_first = false;
	bool ok_last = false;
	bool ok_total = false;
	range.first = value.mid(6, dash - 6).trimmed().toLongLong(&ok_first);
	range.last = value.mid(dash + 1, slash - dash - 1).trimmed().toLongLong(&ok_last);
	range.total = value.mid(slash + 1).trimmed().toLongLong(&ok_total);
	if (!ok_first || !ok_last || !ok_total || range.first < 0
	    || range.last < range.first || range.total <= range.last)
		return std::nullopt;
	return range;
}

QString describe(const TileNetworkResult& result)
{
	if (!result.error_string.isEmpty())
		return result.error_string;
	if (result.http_status)
		return tr("The server returned HTTP status %1.").arg(result.http_status);
	return tr("The remote file could not be read.");
}

/**
 * Validates a range reply for bytes [first, last] of a file of known size
 * and returns exactly those bytes, or a null array.
 */
QByteArray rangeBody(const TileNetworkResult& result, qint64 first, qint64 last, qint64 size)
{
	auto const length = last - first + 1;
	if (result.http_status == 206)
	{
		auto const range = parseContentRange(result.content_range);
		if (!range || range->first != first || range->last != last
		    || range->total != size || result.body.size() != length)
			return {};
		return result.body;
	}
	if (result.http_status == 200 && result.body.size() == size)
		return result.body.mid(first, length);
	return {};
}


/**
 * The ETag to send as If-Range, or empty. Weak tags cannot be used
 * (RFC 9110, 13.1.5).
 */
QByteArray ifRangeTag(const QByteArray& etag)
{
	auto const tag = etag.trimmed();
	if (tag.size() < 2 || !tag.startsWith('"') || !tag.endsWith('"'))
		return {};
	return tag;
}


struct FileState
{
	QUrl url;
	QByteArray url_hash;
	quint64 client_id = 0;
	// Guarded by Filesystem::mutex
	bool ready = false;
	bool initializing = false;
	/** The server has another file now (If-Range failed). Reads fail. */
	bool changed = false;
	QByteArray key_base;
	/** The strong ETag the file was opened with, sent as If-Range. */
	QByteArray etag;
	qint64 size = -1;
	QByteArray header;
};

/** Immutable view of a ready file. */
struct FileView
{
	std::shared_ptr<FileState> file;
	QByteArray key_base;
	qint64 size = 0;
	QByteArray header;
	QByteArray etag;
};

struct Fetch
{
	std::shared_ptr<FileState> file;
	QByteArray key_base;
	QByteArray etag;
	qint64 size = 0;
	qint64 first_block = 0;
	qint64 last_block = -1;
	// Guarded by Filesystem::mutex
	int waiters = 0;
	bool advisory = false;
	bool abandoned = false;
	bool done = false;
	bool ok = false;
	QString error;
	QVector<QByteArray> blocks;
	QVector<Token> tokens;
	int pending_requests = 0;
};

using FetchPtr = std::shared_ptr<Fetch>;

struct Span
{
	qint64 offset = 0;
	qint64 length = 0;
	char* out = nullptr;
};

template <class T>
struct Pending
{
	bool done = false;
	T value {};
};

enum class WaitEnd
{
	Done,
	Cancelled,
	Deadline,
	Unbound,
};


class Filesystem
{
public:
	static Filesystem& instance()
	{
		// Never destroyed: network-thread callbacks may still reference it
		// while the process exits.
		static auto* filesystem = new Filesystem;
		return *filesystem;
	}

	Filesystem()
	{
		memory.setMaxCost(memory_cache_kib);
	}

	// ### Network binding ###

	void bind(TileNetworkManager* manager)
	{
		{
			std::unique_lock lock(network_mutex);
			network = manager;
			bound.store(manager != nullptr);
		}
		QMutexLocker lock(&mutex);
		if (manager && !connected.contains(manager))
		{
			connected.insert(manager);
			QObject::connect(
				manager, &TileNetworkManager::aboutToShutDown, manager,
				[this, manager] { unbind(manager); },
				Qt::DirectConnection);
		}
	}

	void unbind(TileNetworkManager* manager)
	{
		{
			std::unique_lock lock(network_mutex);
			if (network == manager)
			{
				network = nullptr;
				bound.store(false);
			}
		}
		QMutexLocker lock(&mutex);
		connected.remove(manager);
		changed.wakeAll();
	}

	template <class F>
	bool withNetwork(F&& f)
	{
		std::shared_lock lock(network_mutex);
		if (!network)
			return false;
		f(*network);
		return true;
	}

	// ### Waiting ###

	template <class Predicate>
	WaitEnd waitLocked(Predicate done, const QDeadlineTimer& deadline)
	{
		for (;;)
		{
			if (done())
				return WaitEnd::Done;
			if (current_cancellation && *current_cancellation
			    && (*current_cancellation)())
				return WaitEnd::Cancelled;
			if (!bound.load())
				return WaitEnd::Unbound;
			if (deadline.hasExpired())
				return WaitEnd::Deadline;
			auto const remaining = deadline.remainingTime();
			changed.wait(&mutex, QDeadlineTimer(
				remaining < 0 ? wait_slice_ms : std::min<qint64>(wait_slice_ms, remaining)));
		}
	}

	QString message(WaitEnd end)
	{
		switch (end)
		{
		case WaitEnd::Cancelled:
			++stats.cancelled_waits;
			return tr("Reading the remote file was cancelled.");
		case WaitEnd::Deadline:
			return tr("Reading the remote file timed out.");
		case WaitEnd::Unbound:
			return tr("The imagery network is not available.");
		case WaitEnd::Done:
			break;
		}
		return {};
	}

	// ### Files ###

	std::shared_ptr<FileState> file(const QUrl& url)
	{
		auto const key = url.toString(QUrl::FullyEncoded);
		QMutexLocker lock(&mutex);
		auto& entry = files[key];
		// A file found changed on the server is opened afresh (the new
		// header, ETag and blocks) once nothing holds the old state. While
		// a handle is open, opens fail like its reads: GDAL's thread-safe
		// datasets reopen the path per thread, and those must not see a
		// file of other dimensions than the dataset they serve.
		if (!entry
		    || (entry->changed && !entry->initializing && entry.use_count() == 1))
		{
			entry = std::make_shared<FileState>();
			entry->url = url;
			entry->url_hash = hexSha256(key.toUtf8());
			entry->client_id = TileNetworkManager::nextClientId();
		}
		return entry;
	}

	qint64 knownSize(const QUrl& url)
	{
		QMutexLocker lock(&mutex);
		auto const found = files.constFind(url.toString(QUrl::FullyEncoded));
		if (found == files.cend() || !(*found)->ready)
			return -1;
		return (*found)->size;
	}

	std::optional<FileView> open(const std::shared_ptr<FileState>& file, QString* error)
	{
		auto const deadline = defaultDeadline();
		{
			QMutexLocker lock(&mutex);
			auto const end = waitLocked(
				[&] { return file->ready || !file->initializing; }, deadline);
			if (end != WaitEnd::Done)
			{
				*error = message(end);
				return std::nullopt;
			}
			if (file->changed)
			{
				*error = changedMessage();
				return std::nullopt;
			}
			if (file->ready)
				return FileView { file, file->key_base, file->size, file->header, file->etag };
			file->initializing = true;
		}

		FileView view { file, {}, 0, {}, {} };
		auto const ok = loadHeader(*file, deadline, view, error);
		QMutexLocker lock(&mutex);
		file->initializing = false;
		if (ok)
		{
			file->ready = true;
			file->key_base = view.key_base;
			file->size = view.size;
			file->header = view.header;
			file->etag = view.etag;
		}
		changed.wakeAll();
		if (!ok)
			return std::nullopt;
		return view;
	}

	void discard()
	{
		QMutexLocker lock(&mutex);
		files.clear();
		memory.clear();
	}

	Statistics statistics()
	{
		QMutexLocker lock(&mutex);
		return stats;
	}

	// ### Header ###

	bool loadHeader(const FileState& file, const QDeadlineTimer& deadline,
	                FileView& view, QString* error)
	{
		auto offline = true;
		if (!withNetwork([&](TileNetworkManager& n) { offline = n.offlineMode(); }))
		{
			*error = message(WaitEnd::Unbound);
			return false;
		}

		QString network_error;
		if (!offline)
		{
			auto const result = requestRange(
				file, 0, header_bytes - 1, TileRequestPriority::Coverage, deadline, error);
			if (!result)
				return false;
			switch (result->outcome)
			{
			case Outcome::Success:
				return acceptHeader(file, *result, view, error);
			case Outcome::OfflineMiss:
			case Outcome::TransientError:
			case Outcome::Busy:
				// Offline or unreachable: the cache may still have it.
				network_error = describe(*result);
				break;
			default:
				// Rejected by policy, missing, unauthorized: never fall back.
				*error = describe(*result);
				return false;
			}
		}
		if (loadCachedHeader(file, deadline, view, error))
			return true;
		if (!network_error.isEmpty())
			*error = network_error;
		return false;
	}

	bool acceptHeader(const FileState& file, const TileNetworkResult& result,
	                  FileView& view, QString* error)
	{
		qint64 total = -1;
		if (result.http_status == 206)
		{
			auto const range = parseContentRange(result.content_range);
			if (!range || range->first != 0
			    || range->last != std::min(header_bytes, range->total) - 1
			    || result.body.size() != range->last + 1)
			{
				*error = tr("The server did not answer the byte range request correctly.");
				return false;
			}
			total = range->total;
		}
		else if (result.http_status == 200)
		{
			// Only a file no larger than the header request fits the limit.
			total = result.body.size();
		}
		if (total <= 0)
		{
			*error = tr("The remote file is empty or the server does not support byte ranges.");
			return false;
		}

		QByteArray validator;
		if (!result.etag.isEmpty())
			validator = "etag:" + result.etag;
		else if (!result.last_modified.isEmpty())
			validator = "modified:" + result.last_modified + ";size:" + QByteArray::number(total);
		else
			validator = "size:" + QByteArray::number(total);
		view.key_base = hexSha256(file.url_hash + '\n' + validator);
		view.size = total;
		view.header = result.body.left(std::min(total, header_bytes));
		view.etag = ifRangeTag(result.etag);

		QVector<QUrl> keys;
		QVector<QByteArray> blobs;
		{
			QMutexLocker lock(&mutex);
			++stats.range_requests;
			stats.bytes_received += result.body.size();
			for (qint64 block = 0; block * block_size < view.header.size(); ++block)
			{
				auto blob = view.header.mid(block * block_size, block_size);
				rememberLocked(view.key_base, block, blob);
				keys.push_back(blockKey(view.key_base, block));
				blobs.push_back(std::move(blob));
			}
		}
		QJsonObject meta {
			{ QStringLiteral("size"), double(total) },
			{ QStringLiteral("key"), QString::fromLatin1(view.key_base) },
			{ QStringLiteral("etag"), QString::fromLatin1(view.etag) },
		};
		keys.push_back(metaKey(file.url_hash));
		blobs.push_back(QJsonDocument(meta).toJson(QJsonDocument::Compact));
		withNetwork([&](TileNetworkManager& n) {
			n.storeCacheBlobs(std::move(keys), std::move(blobs));
		});
		return true;
	}

	bool loadCachedHeader(const FileState& file, const QDeadlineTimer& deadline,
	                      FileView& view, QString* error)
	{
		auto const unavailable = tr("The remote file is not available offline.");
		auto const meta_blobs = lookup({ metaKey(file.url_hash) }, deadline, error);
		if (!meta_blobs)
			return false;
		auto const meta = QJsonDocument::fromJson(meta_blobs->value(0)).object();
		auto const size = qint64(meta.value(QStringLiteral("size")).toDouble(-1));
		auto const key_base = meta.value(QStringLiteral("key")).toString().toLatin1();
		if (size <= 0 || key_base.size() != 64)
		{
			*error = unavailable;
			return false;
		}
		auto const length = std::min(size, header_bytes);
		QVector<QUrl> keys;
		for (qint64 block = 0; block * block_size < length; ++block)
			keys.push_back(blockKey(key_base, block));
		auto const blobs = lookup(keys, deadline, error);
		if (!blobs)
			return false;
		QByteArray header;
		for (qint64 block = 0; block < keys.size(); ++block)
		{
			auto const& blob = blobs->at(block);
			if (blob.isNull() || blob.size() != blockLength(size, block))
			{
				*error = unavailable;
				return false;
			}
			header += blob;
		}
		view.key_base = key_base;
		view.size = size;
		view.header = header;
		// Reads after going back online must still be of this version.
		view.etag = ifRangeTag(meta.value(QStringLiteral("etag")).toString().toLatin1());
		QMutexLocker lock(&mutex);
		for (qint64 block = 0; block < blobs->size(); ++block)
			rememberLocked(key_base, block, blobs->at(block));
		stats.disk_cache_blocks += blobs->size();
		return true;
	}

	// ### Blocking primitives ###

	TileNetworkRequest rangeRequest(const FileState& file, qint64 first, qint64 last,
	                                TileRequestPriority priority,
	                                const QByteArray& if_range = {}) const
	{
		TileNetworkRequest request;
		request.if_range = if_range;
		request.url = file.url;
		request.client_id = file.client_id;
		request.payload_kind = NetworkPayloadKind::ByteRange;
		request.priority = priority;
		request.range_first = first;
		request.range_last = last;
		request.max_response_bytes = last - first + 1;
		return request;
	}

	std::optional<TileNetworkResult> requestRange(
		const FileState& file, qint64 first, qint64 last,
		TileRequestPriority priority, const QDeadlineTimer& deadline, QString* error)
	{
		auto pending = std::make_shared<Pending<TileNetworkResult>>();
		Token token = 0;
		auto const request = rangeRequest(file, first, last, priority);
		if (!withNetwork([&](TileNetworkManager& n) {
			    token = n.submitDirect(
				    request,
				    [this, pending](Token, const TileNetworkResult& result) {
					    QMutexLocker lock(&mutex);
					    pending->value = result;
					    pending->done = true;
					    changed.wakeAll();
				    });
		    }))
		{
			*error = message(WaitEnd::Unbound);
			return std::nullopt;
		}
		QMutexLocker lock(&mutex);
		auto const end = waitLocked([&] { return pending->done; }, deadline);
		if (end == WaitEnd::Done)
			return pending->value;
		*error = message(end);
		lock.unlock();
		withNetwork([&](TileNetworkManager& n) { n.cancel(token); });
		return std::nullopt;
	}

	std::optional<QVector<QByteArray>> lookup(
		QVector<QUrl> keys, const QDeadlineTimer& deadline, QString* error)
	{
		auto pending = std::make_shared<Pending<QVector<QByteArray>>>();
		if (!withNetwork([&](TileNetworkManager& n) {
			    n.lookupCacheBlobs(
				    std::move(keys),
				    [this, pending](const QVector<QByteArray>& blobs) {
					    QMutexLocker lock(&mutex);
					    pending->value = blobs;
					    pending->done = true;
					    changed.wakeAll();
				    });
		    }))
		{
			*error = message(WaitEnd::Unbound);
			return std::nullopt;
		}
		QMutexLocker lock(&mutex);
		auto const end = waitLocked([&] { return pending->done; }, deadline);
		if (end == WaitEnd::Done)
			return pending->value;
		*error = message(end);
		return std::nullopt;
	}

	// ### Blocks ###

	void rememberLocked(const QByteArray& key_base, qint64 block, const QByteArray& blob)
	{
		memory.insert(memoryKey(key_base, block), new QByteArray(blob),
		              int(std::max<qsizetype>(1, blob.size() / 1024)));
	}

	void eraseInflightLocked(const FetchPtr& fetch)
	{
		for (auto block = fetch->first_block; block <= fetch->last_block; ++block)
		{
			auto const key = memoryKey(fetch->key_base, block);
			auto const found = inflight.constFind(key);
			if (found != inflight.cend() && *found == fetch)
				inflight.remove(key);
		}
	}

	/**
	 * The server has another file than the one opened: forget the open
	 * file's memory blocks and fail its reads; the next open of the URL
	 * starts afresh. Disk blocks stay under the old (URL, ETag) key, where
	 * they cannot mix with the new file, so an offline open still finds
	 * the version last opened.
	 */
	void fileChangedLocked(const FetchPtr& fetch)
	{
		fetch->file->changed = true;
		auto const prefix = QByteArray(fetch->key_base + '/');
		for (auto const& key : memory.keys())
		{
			if (key.startsWith(prefix))
				memory.remove(key);
		}
		completeLocked(fetch, false, changedMessage());
	}

	static QString changedMessage()
	{
		return tr("The remote file changed on the server. Open it again to load the new version.");
	}

	void completeLocked(const FetchPtr& fetch, bool ok, const QString& error = {})
	{
		if (fetch->done)
			return;
		fetch->done = true;
		fetch->ok = ok;
		fetch->error = error;
		eraseInflightLocked(fetch);
		changed.wakeAll();
	}

	/**
	 * Plans fetches for the missing blocks. Returns fetches to start.
	 * Joined and new fetches are appended to waits (with a waiter reference)
	 * unless advisory.
	 */
	QVector<FetchPtr> planLocked(const FileView& view, const std::vector<qint64>& blocks,
	                             bool advisory, QHash<qint64, QByteArray>* have,
	                             QVector<FetchPtr>* waits)
	{
		std::vector<qint64> missing;
		for (auto const block : blocks)
		{
			auto const key = memoryKey(view.key_base, block);
			if (auto const* blob = memory.object(key))
			{
				if (have)
					have->insert(block, *blob);
				++stats.memory_cache_hits;
				continue;
			}
			auto const found = inflight.constFind(key);
			if (found != inflight.cend())
			{
				if (waits && !waits->contains(*found))
				{
					++(*found)->waiters;
					waits->push_back(*found);
				}
				continue;
			}
			missing.push_back(block);
		}

		QVector<FetchPtr> to_start;
		for (std::size_t index = 0; index < missing.size();)
		{
			auto fetch = std::make_shared<Fetch>();
			fetch->file = view.file;
			fetch->key_base = view.key_base;
			fetch->etag = view.etag;
			fetch->size = view.size;
			fetch->first_block = missing[index];
			fetch->last_block = missing[index];
			++index;
			while (index < missing.size()
			       && missing[index] == fetch->last_block + 1
			       && fetch->last_block - fetch->first_block + 1 < max_run_blocks)
			{
				fetch->last_block = missing[index];
				++index;
			}
			fetch->blocks.resize(fetch->last_block - fetch->first_block + 1);
			fetch->advisory = advisory;
			for (auto block = fetch->first_block; block <= fetch->last_block; ++block)
				inflight.insert(memoryKey(view.key_base, block), fetch);
			if (waits)
			{
				fetch->waiters = 1;
				waits->push_back(fetch);
			}
			to_start.push_back(fetch);
		}
		return to_start;
	}

	void start(const FetchPtr& fetch)
	{
		QVector<QUrl> keys;
		for (auto block = fetch->first_block; block <= fetch->last_block; ++block)
			keys.push_back(blockKey(fetch->key_base, block));
		if (!withNetwork([&](TileNetworkManager& n) {
			    n.lookupCacheBlobs(
				    std::move(keys),
				    [this, fetch](const QVector<QByteArray>& blobs) {
					    onCacheLookup(fetch, blobs);
				    });
		    }))
		{
			QMutexLocker lock(&mutex);
			completeLocked(fetch, false, message(WaitEnd::Unbound));
		}
	}

	/** Network thread. */
	void onCacheLookup(const FetchPtr& fetch, const QVector<QByteArray>& blobs)
	{
		std::vector<std::pair<qint64, qint64>> runs;
		{
			QMutexLocker lock(&mutex);
			if (fetch->abandoned)
			{
				completeLocked(fetch, false, tr("Reading the remote file was cancelled."));
				return;
			}
			for (qsizetype index = 0; index < fetch->blocks.size(); ++index)
			{
				auto const block = fetch->first_block + index;
				auto const& blob = blobs.value(index);
				if (!blob.isNull() && blob.size() == blockLength(fetch->size, block))
				{
					fetch->blocks[index] = blob;
					rememberLocked(fetch->key_base, block, blob);
					++stats.disk_cache_blocks;
				}
				else if (!runs.empty() && runs.back().second == block - 1)
				{
					runs.back().second = block;
				}
				else
				{
					runs.emplace_back(block, block);
				}
			}
			fetch->pending_requests = int(runs.size());
			if (runs.empty())
			{
				completeLocked(fetch, true);
				return;
			}
		}

		for (auto const& [first_block, last_block] : runs)
		{
			auto const first = first_block * block_size;
			auto const last = std::min((last_block + 1) * block_size, fetch->size) - 1;
			auto const request = rangeRequest(
				*fetch->file, first, last, TileRequestPriority::Visible, fetch->etag);
			Token token = 0;
			auto const submitted = withNetwork([&](TileNetworkManager& n) {
				token = n.submitDirect(
					request,
					[this, fetch, first_block = first_block, last_block = last_block](
						Token, const TileNetworkResult& result) {
						onRange(fetch, first_block, last_block, result);
					});
			});
			QMutexLocker lock(&mutex);
			if (!submitted)
			{
				completeLocked(fetch, false, message(WaitEnd::Unbound));
				return;
			}
			fetch->tokens.push_back(token);
			if (fetch->abandoned)
			{
				lock.unlock();
				withNetwork([&](TileNetworkManager& n) { n.cancel(token); });
			}
		}
	}

	/** Network thread. */
	void onRange(const FetchPtr& fetch, qint64 first_block, qint64 last_block,
	             const TileNetworkResult& result)
	{
		auto const first = first_block * block_size;
		auto const last = std::min((last_block + 1) * block_size, fetch->size) - 1;
		QVector<QUrl> keys;
		QVector<QByteArray> blobs;
		{
			QMutexLocker lock(&mutex);
			auto const replaced = !fetch->etag.isEmpty()
				&& ((result.outcome != Outcome::Success && result.http_status == 200)
				    || (result.outcome == Outcome::Success
				        && (result.http_status == 200
				            || (!result.etag.trimmed().isEmpty()
				                && result.etag.trimmed() != fetch->etag))));
			if (replaced)
			{
				fileChangedLocked(fetch);
				return;
			}
			if (result.outcome != Outcome::Success)
			{
				completeLocked(fetch, false, describe(result));
				return;
			}
			++stats.range_requests;
			stats.bytes_received += result.body.size();
			auto const body = rangeBody(result, first, last, fetch->size);
			if (body.isNull())
			{
				completeLocked(fetch, false, tr(
					"The remote file changed or the server did not answer "
					"the byte range request correctly."));
				return;
			}
			for (auto block = first_block; block <= last_block; ++block)
			{
				auto blob = body.mid((block - first_block) * block_size, block_size);
				fetch->blocks[block - fetch->first_block] = blob;
				rememberLocked(fetch->key_base, block, blob);
				keys.push_back(blockKey(fetch->key_base, block));
				blobs.push_back(std::move(blob));
			}
			if (--fetch->pending_requests == 0)
				completeLocked(fetch, true);
		}
		withNetwork([&](TileNetworkManager& n) {
			n.storeCacheBlobs(std::move(keys), std::move(blobs));
		});
	}

	static std::vector<qint64> blocksFor(const QVector<Span>& spans, const FileView& view)
	{
		std::vector<qint64> blocks;
		for (auto const& span : spans)
		{
			if (span.length <= 0 || span.offset + span.length <= view.header.size())
				continue;
			for (auto block = span.offset / block_size;
			     block <= (span.offset + span.length - 1) / block_size; ++block)
				blocks.push_back(block);
		}
		std::sort(blocks.begin(), blocks.end());
		blocks.erase(std::unique(blocks.begin(), blocks.end()), blocks.end());
		return blocks;
	}

	bool read(const FileView& view, const QVector<Span>& spans, QString* error)
	{
		for (auto const& span : spans)
		{
			if (span.offset < 0 || span.length < 0 || span.offset + span.length > view.size)
			{
				*error = tr("Read beyond the end of the remote file.");
				return false;
			}
		}

		{
			QMutexLocker lock(&mutex);
			if (view.file->changed)
			{
				*error = changedMessage();
				return false;
			}
		}

		auto const blocks = blocksFor(spans, view);
		QHash<qint64, QByteArray> have;
		if (!blocks.empty())
		{
			auto const deadline = defaultDeadline();
			QVector<FetchPtr> waits;
			QVector<FetchPtr> to_start;
			{
				QMutexLocker lock(&mutex);
				to_start = planLocked(view, blocks, false, &have, &waits);
			}
			for (auto const& fetch : std::as_const(to_start))
				start(fetch);

			QVector<Token> to_cancel;
			{
				QMutexLocker lock(&mutex);
				auto const end = waitLocked([&] {
					return std::all_of(waits.cbegin(), waits.cend(), [](auto const& f) { return f->done; })
					       || std::any_of(waits.cbegin(), waits.cend(), [](auto const& f) { return f->done && !f->ok; });
				}, deadline);
				QString failure;
				if (end != WaitEnd::Done)
				{
					failure = message(end);
				}
				else
				{
					for (auto const& fetch : std::as_const(waits))
					{
						if (fetch->done && !fetch->ok)
						{
							failure = fetch->error;
							break;
						}
					}
				}
				for (auto const& fetch : std::as_const(waits))
				{
					if (failure.isEmpty())
					{
						for (qsizetype index = 0; index < fetch->blocks.size(); ++index)
							have.insert(fetch->first_block + index, fetch->blocks.at(index));
					}
					if (--fetch->waiters <= 0 && !fetch->done && !fetch->advisory)
					{
						fetch->abandoned = true;
						to_cancel += fetch->tokens;
						eraseInflightLocked(fetch);
					}
				}
				if (!failure.isEmpty())
				{
					*error = failure;
					lock.unlock();
					withNetwork([&](TileNetworkManager& n) {
						for (auto const token : std::as_const(to_cancel))
							n.cancel(token);
					});
					return false;
				}
			}
		}

		for (auto const& span : spans)
		{
			if (span.length <= 0)
				continue;
			if (span.offset + span.length <= view.header.size())
			{
				std::memcpy(span.out, view.header.constData() + span.offset, std::size_t(span.length));
				continue;
			}
			auto position = span.offset;
			auto const end = span.offset + span.length;
			while (position < end)
			{
				auto const block = position / block_size;
				auto const blob = have.value(block);
				auto const within = position - block * block_size;
				auto const count = std::min(end - position, qint64(blob.size()) - within);
				if (blob.size() != blockLength(view.size, block) || count <= 0)
				{
					*error = tr("The remote file data is incomplete.");
					return false;
				}
				std::memcpy(span.out + (position - span.offset), blob.constData() + within, std::size_t(count));
				position += count;
			}
		}
		return true;
	}

	/** True when some block of span is neither in memory nor being fetched. */
	bool needsFetch(const FileView& view, const Span& span)
	{
		auto const blocks = blocksFor({ span }, view);
		QMutexLocker lock(&mutex);
		return std::any_of(blocks.cbegin(), blocks.cend(), [&](qint64 block) {
			auto const key = memoryKey(view.key_base, block);
			return !memory.contains(key) && !inflight.contains(key);
		});
	}

	void advise(const FileView& view, const QVector<Span>& spans)
	{
		auto blocks = blocksFor(spans, view);
		auto const limit = std::size_t(max_advise_bytes / block_size);
		if (blocks.size() > limit)
			blocks.resize(limit);
		QVector<FetchPtr> to_start;
		{
			QMutexLocker lock(&mutex);
			to_start = planLocked(view, blocks, true, nullptr, nullptr);
		}
		for (auto const& fetch : std::as_const(to_start))
			start(fetch);
	}

	QMutex mutex;
	QWaitCondition changed;
	std::shared_mutex network_mutex;
	TileNetworkManager* network = nullptr;
	std::atomic_bool bound { false };
	QSet<TileNetworkManager*> connected;
	QHash<QString, std::shared_ptr<FileState>> files;
	QCache<QByteArray, QByteArray> memory;
	QHash<QByteArray, FetchPtr> inflight;
	Statistics stats;
};


// ### GDAL plugin callbacks ###

struct Handle
{
	FileView view;
	vsi_l_offset position = 0;
	qint64 last_read_end = -1;
	qint64 readahead = 0;
	bool eof = false;
	bool error = false;
};

QUrl urlFromCallbackName(const char* name)
{
	if (!name)
		return {};
	return urlForPath(QString::fromLatin1(prefix_text) + QString::fromUtf8(name));
}

void* vsiOpen(void*, const char* filename, const char* access)
{
	if (!access || std::strpbrk(access, "wa+"))
	{
		errno = EACCES;
		return nullptr;
	}
	auto const url = urlFromCallbackName(filename);
	if (!url.isValid())
	{
		errno = ENOENT;
		return nullptr;
	}
	auto& filesystem = Filesystem::instance();
	QString error;
	auto view = filesystem.open(filesystem.file(url), &error);
	last_open_error = error;
	if (!view)
	{
		CPLError(CE_Failure, CPLE_OpenFailed, "%s", error.toUtf8().constData());
		errno = ENOENT;
		return nullptr;
	}
	return new Handle { std::move(*view) };
}

int vsiStat(void*, const char* filename, VSIStatBufL* stat_buffer, int)
{
	// Never touches the network: only files already opened in this process
	// are known to exist. GDAL therefore cannot probe for sidecar files.
	auto const url = urlFromCallbackName(filename);
	auto const size = url.isValid() ? Filesystem::instance().knownSize(url) : -1;
	if (size < 0)
	{
		errno = ENOENT;
		return -1;
	}
	stat_buffer->st_mode = S_IFREG | 0444;
	stat_buffer->st_size = size;
	return 0;
}

char** vsiReadDir(void*, const char*, int)
{
	return nullptr;
}

char** vsiSiblingFiles(void*, const char*)
{
	// No sidecars (.ovr, .aux.xml, .msk): don't let GDAL probe for them.
	return static_cast<char**>(CPLCalloc(1, sizeof(char*)));
}

vsi_l_offset vsiTell(void* file)
{
	return static_cast<Handle*>(file)->position;
}

int vsiSeek(void* file, vsi_l_offset offset, int whence)
{
	auto* handle = static_cast<Handle*>(file);
	switch (whence)
	{
	case SEEK_SET:
		handle->position = offset;
		break;
	case SEEK_CUR:
		handle->position += offset;
		break;
	case SEEK_END:
		handle->position = vsi_l_offset(handle->view.size) + offset;
		break;
	default:
		errno = EINVAL;
		return -1;
	}
	handle->eof = false;
	return 0;
}

size_t vsiRead(void* file, void* buffer, size_t size, size_t count)
{
	auto* handle = static_cast<Handle*>(file);
	auto const requested = qint64(size * count);
	if (requested <= 0)
		return 0;
	auto const file_size = vsi_l_offset(handle->view.size);
	if (handle->position >= file_size)
	{
		handle->eof = true;
		return 0;
	}
	auto const available = qint64(std::min<vsi_l_offset>(vsi_l_offset(requested), file_size - handle->position));
	auto const offset = qint64(handle->position);
	// Small forward reads (FlatGeobuf features and index nodes) would cost
	// one round trip per block. When a read that continues the previous one
	// misses the cache, fetch a window beyond it in the same request (an
	// advisory fetch which this read joins), doubling the window on each
	// such miss. Reads after a seek reset it, so filtered reads of scattered
	// features fetch little beyond what they use.
	auto const sequential = handle->last_read_end >= 0
	                        && offset >= handle->last_read_end
	                        && offset - handle->last_read_end <= sequential_gap;
	if (!sequential)
		handle->readahead = 0;
	handle->last_read_end = offset + available;
	auto& filesystem = Filesystem::instance();
	if (sequential && offset + available > handle->view.header.size()
	    && filesystem.needsFetch(handle->view, Span { offset, available, nullptr }))
	{
		handle->readahead = std::min(max_readahead, std::max(2 * block_size, 2 * handle->readahead));
		auto const length = std::min(available + handle->readahead, handle->view.size - offset);
		filesystem.advise(handle->view, { Span { offset, length, nullptr } });
	}
	QString error;
	if (!filesystem.read(
		    handle->view,
		    { Span { offset, available, static_cast<char*>(buffer) } },
		    &error))
	{
		handle->error = true;
		++read_failures;
		CPLError(CE_Failure, CPLE_FileIO, "%s", error.toUtf8().constData());
		return 0;
	}
	handle->position += vsi_l_offset(available);
	if (available < requested)
		handle->eof = true;
	return size_t(available) / size;
}

int vsiReadMultiRange(void* file, int count, void** data,
                      const vsi_l_offset* offsets, const size_t* sizes)
{
	auto* handle = static_cast<Handle*>(file);
	QVector<Span> spans;
	spans.reserve(count);
	for (int index = 0; index < count; ++index)
		spans.push_back({ qint64(offsets[index]), qint64(sizes[index]), static_cast<char*>(data[index]) });
	QString error;
	if (!Filesystem::instance().read(handle->view, spans, &error))
	{
		handle->error = true;
		++read_failures;
		CPLError(CE_Failure, CPLE_FileIO, "%s", error.toUtf8().constData());
		return -1;
	}
	return 0;
}

void vsiAdviseRead(void* file, int count, const vsi_l_offset* offsets, const size_t* sizes)
{
	auto* handle = static_cast<Handle*>(file);
	QVector<Span> spans;
	for (int index = 0; index < count; ++index)
	{
		auto const offset = qint64(offsets[index]);
		auto const length = std::min<qint64>(qint64(sizes[index]), handle->view.size - offset);
		if (offset >= 0 && length > 0)
			spans.push_back({ offset, length, nullptr });
	}
	Filesystem::instance().advise(handle->view, spans);
}

int vsiEof(void* file)
{
	return static_cast<Handle*>(file)->eof ? 1 : 0;
}

int vsiError(void* file)
{
	return static_cast<Handle*>(file)->error ? 1 : 0;
}

void vsiClearErr(void* file)
{
	auto* handle = static_cast<Handle*>(file);
	handle->eof = false;
	handle->error = false;
}

int vsiClose(void* file)
{
	delete static_cast<Handle*>(file);
	return 0;
}

}  // namespace


const char* prefix()
{
	return prefix_text;
}

bool isMapperVsiPath(const QString& path)
{
	return path.startsWith(QLatin1String(prefix_text), Qt::CaseInsensitive);
}

QString pathForUrl(const QUrl& url)
{
	auto const scheme = url.scheme().toLower();
	if (!url.isValid() || (scheme != QLatin1String("https") && scheme != QLatin1String("http"))
	    || url.host().isEmpty() || !url.userInfo().isEmpty() || url.hasFragment())
		return {};
	auto path = url.path(QUrl::FullyEncoded);
	if (path.isEmpty())
		path = QStringLiteral("/");
	QString result = QLatin1String(prefix_text) + scheme + QLatin1Char('/')
	                 + url.authority(QUrl::FullyEncoded) + path;
	if (url.hasQuery())
		result += QLatin1Char('?') + url.query(QUrl::FullyEncoded);
	if (result.contains(QLatin1String("//")))
		return {};
	return result;
}

QUrl urlForPath(const QString& path)
{
	if (!isMapperVsiPath(path))
		return {};
	auto const rest = QStringView(path).mid(qsizetype(std::strlen(prefix_text)));
	auto const slash = rest.indexOf(QLatin1Char('/'));
	if (slash <= 0)
		return {};
	auto const scheme = rest.left(slash).toString().toLower();
	if (scheme != QLatin1String("https") && scheme != QLatin1String("http"))
		return {};
	QString const text = scheme + QLatin1String("://") + rest.mid(slash + 1).toString();
	auto const url = QUrl::fromEncoded(text.toUtf8(), QUrl::StrictMode);
	if (!url.isValid() || url.host().isEmpty() || !url.userInfo().isEmpty() || url.hasFragment())
		return {};
	return url;
}

void install(imagery::TileNetworkManager& network)
{
	static std::once_flag once;
	std::call_once(once, [] {
		auto* callbacks = VSIAllocFilesystemPluginCallbacksStruct();
		callbacks->pUserData = nullptr;
		callbacks->stat = vsiStat;
		callbacks->read_dir = vsiReadDir;
		callbacks->open = vsiOpen;
		callbacks->tell = vsiTell;
		callbacks->seek = vsiSeek;
		callbacks->read = vsiRead;
		callbacks->read_multi_range = vsiReadMultiRange;
		callbacks->eof = vsiEof;
		callbacks->close = vsiClose;
		// Our own block cache; GDAL's buffering would hide the read pattern.
		callbacks->nBufferSize = 0;
		callbacks->nCacheSize = 0;
		callbacks->sibling_files = vsiSiblingFiles;
		callbacks->advise_read = vsiAdviseRead;
		callbacks->error = vsiError;
		callbacks->clear_err = vsiClearErr;
		VSIInstallPluginHandler(prefix_text, callbacks);
		// The handler keeps its own copy.
		VSIFreeFilesystemPluginCallbacksStruct(callbacks);
	});
	Filesystem::instance().bind(&network);
}

QString lastOpenError()
{
	return last_open_error;
}

bool isBound()
{
	return Filesystem::instance().bound.load();
}

QString prefetch(const QString& path, const std::function<bool()>& is_cancelled)
{
	auto const url = urlForPath(path);
	if (!url.isValid())
		return tr("Not a valid remote file path.");
	std::optional<CancellationScope> scope;
	if (is_cancelled)
		scope.emplace(is_cancelled);
	auto& filesystem = Filesystem::instance();
	QString error;
	if (!filesystem.open(filesystem.file(url), &error))
		return error.isEmpty() ? tr("The remote file could not be read.") : error;
	return {};
}

void prefetchAsync(
	const QString& path,
	QObject* receiver,
	std::function<void(const QString& error)> done,
	std::shared_ptr<std::atomic_bool> cancel)
{
	QPointer<QObject> guarded_receiver(receiver);
	QThreadPool::globalInstance()->start(
		[path, guarded_receiver, done = std::move(done), cancel = std::move(cancel)]() mutable {
			auto const error = prefetch(path, [cancel] { return cancel && cancel->load(); });
			auto* application = QCoreApplication::instance();
			if (!application)
				return;
			QMetaObject::invokeMethod(
				application,
				[guarded_receiver, done = std::move(done), error] {
					if (guarded_receiver)
						done(error);
				},
				Qt::QueuedConnection);
		});
}

quint64 readFailures()
{
	return read_failures;
}

void discardMemoryState()
{
	Filesystem::instance().discard();
}

Statistics statistics()
{
	return Filesystem::instance().statistics();
}


CancellationScope::CancellationScope(std::function<bool()> is_cancelled)
 : is_cancelled(std::move(is_cancelled))
 , previous(current_cancellation)
{
	current_cancellation = &this->is_cancelled;
}

CancellationScope::~CancellationScope()
{
	current_cancellation = previous;
}

}  // namespace MapperVsi

}  // namespace OpenOrienteering
