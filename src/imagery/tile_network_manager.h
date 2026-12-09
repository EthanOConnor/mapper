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

#ifndef OPENORIENTEERING_TILE_NETWORK_MANAGER_H
#define OPENORIENTEERING_TILE_NETWORK_MANAGER_H

#include <atomic>
#include <chrono>
#include <functional>
#include <limits>

#include <QByteArray>
#include <QHash>
#include <QMutex>
#include <QObject>
#include <QSet>
#include <QString>
#include <QUrl>
#include <QVector>

class QThread;
class QHostAddress;

namespace OpenOrienteering::imagery {

enum class TileRequestPriority
{
	Coverage,
	Visible,
	Background,
};

enum class NetworkPayloadKind
{
	TileImage,
	JsonDocument,
	/**
	 * One HTTP byte range of a remote file (cloud-optimized raster or vector).
	 *
	 * Qt's HTTP cache neither serves Range requests nor stores 206 replies, so
	 * byte ranges bypass it: offline mode answers OfflineMiss without network
	 * access, and callers keep blocks with storeCacheBlobs().
	 */
	ByteRange,
};

struct TileNetworkRequest
{
	QUrl url;
	quint64 client_id = 0;
	quint64 generation = 0;
	quint64 user_data = 0;
	TileRequestPriority priority = TileRequestPriority::Visible;
	NetworkPayloadKind payload_kind = NetworkPayloadKind::TileImage;
	double distance_priority = 0;
	QString referer;
	QVector<int> empty_http_status_codes = { 204, 404 };
	QByteArray if_none_match;
	QByteArray if_modified_since;
	/** Zero uses Config::max_response_bytes. */
	qint64 max_response_bytes = 0;
	/** ByteRange only: first and last byte (inclusive) of the range. */
	qint64 range_first = -1;
	qint64 range_last = -1;
	/**
	 * ByteRange only: an entity tag sent as If-Range. A 200 reply (the
	 * server has a different file now) is aborted at its headers and
	 * reported as PermanentError with http_status 200 and the new etag,
	 * without downloading the file.
	 */
	QByteArray if_range;
	/**
	 * Ephemeral credential injected by TileNetworkManager for an explicitly
	 * trusted origin. Never serialized into an imagery source or map.
	 */
	QByteArray bearer_token;
	QByteArray credential_identity;
	QString credential_origin;
	quint64 credential_generation = 0;
};

struct TileNetworkResult
{
	enum class Outcome
	{
		Success,
		NotModified,
		EmptyTile,
		Cancelled,
		OfflineMiss,
		/** A bounded scheduler queue is full; the request may be retried later. */
		Busy,
		TransientError,
		PermanentError,
		/** The request is invalid or disallowed by network policy. */
		Rejected,
	};

	Outcome outcome = Outcome::PermanentError;
	QByteArray body;
	QString content_type;
	QString error_string;
	QUrl final_url;
	QByteArray etag;
	QByteArray last_modified;
	/** Raw Content-Range response header, for ByteRange requests. */
	QByteArray content_range;
	int http_status = 0;
	bool from_cache = false;
	/** Rejected because a network destination was private/non-global. */
	bool private_network_rejected = false;
	/** Exact URL whose origin failed the private-network policy. */
	QUrl private_network_rejected_url;
	/** Rejection was caused by an explicit user revocation, not discovery. */
	bool private_network_permission_revoked = false;
	quint64 client_id = 0;
	quint64 generation = 0;
	quint64 user_data = 0;
};

/**
 * Application-scoped, bounded HTTP scheduler for online imagery resources.
 *
 * A single QNetworkAccessManager and QNetworkDiskCache live on a dedicated
 * event-loop thread. Public methods are thread-safe. Results are emitted on
 * this object's thread and retain the caller's client/generation/user fields.
 *
 * Requests are owner-fair: clients rotate before priority is considered, and
 * each client's coverage, visible, then background work is ordered by distance.
 * The manager enforces total, per-host, per-client, and pending limits.
 *
 * Tile images and OIC catalogs share one connection pool and disk cache while
 * retaining resource-specific Accept, cache, conditional-request, and body
 * limit behavior. Only HTTP(S) URLs without embedded credentials are accepted.
 * Cookies and HTTP authentication are disabled. Redirects are validated
 * explicitly and HTTPS downgrades are rejected by default. Response bodies and
 * time are bounded before parsing or image decoding. Active requests reserve
 * bounded result-delivery slots and body bytes until the application thread
 * consumes their completion, preventing a blocked UI event loop from growing
 * an unbounded cross-thread body backlog.
 *
 * Unapproved hostnames re-enter DNS preflight for retries and redirects, and
 * successful decisions expire after one second of scheduler waiting.
 * QNetworkAccessManager performs the eventual connection resolution itself,
 * so this substantially narrows but cannot entirely remove the DNS-rebinding
 * interval without bypassing Qt's TLS and HTTP cache stack.
 */
/**
 * Diagnostic timing log for online imagery, off unless the environment
 * variable MAPPER_IMAGERY_LOG names a file. Lines are appended as CSV
 * (see the header line written when the file is opened). Thread-safe.
 */
bool imageryTimingLogEnabled();
void imageryTimingLog(const QString& line);

class TileNetworkManager final : public QObject
{
Q_OBJECT

public:
	using Token = quint64;
	/**
	 * Receives a result on the manager's network thread.
	 *
	 * It must not block and must not wait for any other thread. It may call
	 * submitDirect(), cancel(), and the cache-blob functions, which only queue.
	 */
	using DirectCallback = std::function<void(Token, const TileNetworkResult&)>;
	/** Cache blobs, in key order; a null QByteArray for a missing key. */
	using CacheBlobsCallback = std::function<void(const QVector<QByteArray>&)>;
	/** Scheme of the synthetic keys accepted by the cache-blob functions. */
	static constexpr char cache_blob_scheme[] = "mapper-range";

	struct Config
	{
		QString cache_directory;
		/** Negative: sized from the system (see imageryDiskCacheBudget()). */
		qint64 disk_cache_bytes = -1;
#ifdef Q_OS_ANDROID
		int max_active_total = 6;
		int max_active_per_client = 4;
		/** Active requests plus results awaiting application-thread delivery. */
		int max_outstanding_results = 16;
		/** Reserved response limits for those outstanding requests/results. */
		qint64 max_outstanding_response_bytes = qint64(48) << 20;
#else
		int max_active_total = 12;
		int max_active_per_client = 6;
		/** Active requests plus results awaiting application-thread delivery. */
		int max_outstanding_results = 48;
		/** Reserved response limits for those outstanding requests/results. */
		qint64 max_outstanding_response_bytes = qint64(192) << 20;
#endif
		int max_active_per_host = 6;
		/**
		 * Limits for requests carrying a registered bearer credential to its
		 * own origin (the user's Map Studio server). They replace the limits
		 * above, which are meant for public tile servers: this origin is
		 * served over HTTP/2 behind a tunnel, so tiles are latency-bound and
		 * many layers share one host.
		 */
#ifdef Q_OS_ANDROID
		int max_active_per_credentialed_host = 12;
		int max_active_per_credentialed_client = 12;
#else
		int max_active_per_credentialed_host = 24;
		int max_active_per_credentialed_client = 24;
#endif
		int max_pending_total = 2048;
		int max_pending_per_client = 256;
		/** Bounds for long-lived scheduler/cache bookkeeping. Zero retains none. */
		int max_negative_cache_entries = 4096;
		int max_client_history_entries = 4096;
		int max_host_backoff_entries = 1024;
		int max_destination_cache_entries = 1024;
		int max_redirects = 5;
		int max_retries = 2;
		int retry_base_delay_ms = 400;
		int retry_max_delay_ms = 15'000;
		int negative_cache_ttl_ms = 5 * 60 * 1000;
		qint64 max_response_bytes = 20 * 1024 * 1024;
		std::chrono::milliseconds first_byte_timeout = std::chrono::seconds(10);
		std::chrono::milliseconds transfer_timeout = std::chrono::seconds(20);
		std::chrono::milliseconds absolute_timeout = std::chrono::seconds(45);
		QByteArray user_agent;
		QSet<QString> approved_private_origins;
		/** Intended for deterministic tests and explicitly trusted deployments. */
		bool allow_private_networks = false;
		bool allow_https_downgrade = false;
	};

	explicit TileNetworkManager(QObject* parent = nullptr);
	explicit TileNetworkManager(Config config, QObject* parent = nullptr);
	~TileNetworkManager() override;

	TileNetworkManager(const TileNetworkManager&) = delete;
	TileNetworkManager& operator=(const TileNetworkManager&) = delete;

	static TileNetworkManager& instance();
	static quint64 nextClientId();
	static QString canonicalOrigin(const QUrl& url);
	/** True only for destinations which may be contacted without approval. */
	static bool isPublicDestinationAddress(const QHostAddress& address);

	Token submit(TileNetworkRequest request);
	/**
	 * Submits a request whose result goes to callback on the network thread,
	 * not through finished().
	 *
	 * This is for callers that block a thread, possibly the application
	 * thread, until the result arrives (GDAL VSI reads). The application
	 * thread's event loop is never involved, so such a wait cannot deadlock on
	 * it: direct requests do not take result-delivery slots, which only the
	 * application thread releases. The callback runs exactly once, with
	 * Cancelled when the manager shuts down first. Private-network rejections
	 * are also emitted through finished() so that pending-origin review sees
	 * them. All policy (offline mode, private origins, credentials, redirects,
	 * limits) applies as for submit().
	 */
	Token submitDirect(TileNetworkRequest request, DirectCallback callback);

	/**
	 * Stores blobs in the shared HTTP disk cache under synthetic keys.
	 *
	 * Keys must use cache_blob_scheme, so they never collide with HTTP
	 * responses. The cache's size limit and eviction apply. Asynchronous.
	 */
	void storeCacheBlobs(QVector<QUrl> keys, QVector<QByteArray> blobs);
	/** Looks up cache blobs; callback runs on the network thread. */
	void lookupCacheBlobs(QVector<QUrl> keys, CacheBlobsCallback callback);
	void cancel(Token token);
	void cancelClient(
		quint64 client_id,
		quint64 through_generation = std::numeric_limits<quint64>::max());

	void setOfflineMode(bool offline);
	bool offlineMode() const noexcept;
	bool approvePrivateOrigin(const QUrl& url);
	bool revokePrivateOrigin(const QUrl& url);
	bool isPrivateOriginApproved(const QUrl& url) const;

	/**
	 * Register an in-memory bearer credential for one exact origin.
	 * The credential is attached only in transport and is never serialized into
	 * an imagery source, map, or HTTP cache entry.
	 */
	bool setBearerCredential(const QUrl& origin, QByteArray token, QByteArray identity);
	void clearBearerCredential(const QUrl& origin);
	void clearBearerCredentials();

signals:
	/** Emitted at the start of destruction, on the manager's thread. */
	void aboutToShutDown();
	void offlineModeChanged(bool offline);
	void privateOriginApprovalChanged(
		const QString& origin,
		bool approved);
	/** Emitted whenever an origin's authenticated identity changes or is removed. */
	void bearerCredentialChanged(const QString& origin);
	void finished(
		OpenOrienteering::imagery::TileNetworkManager::Token token,
		const OpenOrienteering::imagery::TileNetworkResult& result);

private:
	class Worker;
	struct NetworkModeSnapshot
	{
		bool offline = false;
		quint64 generation = 0;
	};
	NetworkModeSnapshot networkModeSnapshot() const;
	quint64 privateOriginGeneration(const QString& origin) const;
	void acknowledgeDeliveredResult(qint64 reserved_response_bytes);

	Config config_;
	QThread* network_thread_ = nullptr;
	Worker* worker_ = nullptr;
	std::atomic<Token> next_token_ { 1 };
	std::atomic_bool offline_ { false };
	std::atomic<quint64> network_mode_generation_ { 1 };
	mutable QMutex network_mode_mutex_;
	mutable QMutex permissions_mutex_;
	struct BearerCredential
	{
		QByteArray token;
		QByteArray identity;
		quint64 generation = 0;
	};
	mutable QMutex credentials_mutex_;
	QHash<QString, BearerCredential> bearer_credentials_;
	quint64 next_credential_generation_ = 1;
	QSet<QString> approved_private_origins_;
	QHash<QString, quint64> private_origin_generations_;
	quint64 next_private_origin_generation_ = 1;
	quint64 credentialGeneration(const QString& origin) const;
};

}  // namespace OpenOrienteering::imagery

Q_DECLARE_METATYPE(OpenOrienteering::imagery::TileNetworkResult)

#endif
