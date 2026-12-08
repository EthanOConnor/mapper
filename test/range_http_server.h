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

#ifndef OPENORIENTEERING_RANGE_HTTP_SERVER_H
#define OPENORIENTEERING_RANGE_HTTP_SERVER_H

#include <algorithm>
#include <memory>

#include <QByteArray>
#include <QHash>
#include <QHostAddress>
#include <QMetaObject>
#include <QMutex>
#include <QMutexLocker>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QTcpServer>
#include <QTcpSocket>
#include <QThread>
#include <QUrl>
#include <QVector>

/**
 * A loopback HTTP/1.1 file server with byte-range support, for tests.
 *
 * It runs on its own thread, so it keeps answering while the test's main
 * thread is blocked inside a synchronous GDAL read. It implements what the
 * G16 contract requires of Map Studio: GET with a single `Range: bytes=a-b`
 * (206 and Content-Range), plain GET (200), HEAD, ETag and Accept-Ranges,
 * If-Range (200 with the whole file when the tag differs), and optionally a
 * required bearer token (401 otherwise).
 */
class RangeHttpServer
{
public:
	struct Request
	{
		QByteArray method;
		QString path;
		QByteArray range;
		QByteArray if_range;
		QByteArray authorization;
		qint64 body_bytes = 0;
	};

	RangeHttpServer()
	{
		thread_.setObjectName(QStringLiteral("Test range server"));
		worker_ = new Worker(state_);
		worker_->moveToThread(&thread_);
		thread_.start();
		QMetaObject::invokeMethod(
			worker_, [worker = worker_] { worker->listen(); },
			Qt::BlockingQueuedConnection);
	}

	~RangeHttpServer()
	{
		QMetaObject::invokeMethod(
			worker_, [worker = worker_] { worker->shutdown(); delete worker; },
			Qt::BlockingQueuedConnection);
		thread_.quit();
		thread_.wait();
	}

	RangeHttpServer(const RangeHttpServer&) = delete;
	RangeHttpServer& operator=(const RangeHttpServer&) = delete;

	QUrl url(const QString& path) const
	{
		QMutexLocker lock(&state_->mutex);
		return QUrl(QStringLiteral("http://127.0.0.1:%1%2")
		            .arg(state_->port).arg(path));
	}

	quint16 port() const
	{
		QMutexLocker lock(&state_->mutex);
		return state_->port;
	}

	void setFile(const QString& path, QByteArray content, QByteArray etag = {})
	{
		QMutexLocker lock(&state_->mutex);
		state_->files.insert(path, { std::move(content), std::move(etag) });
	}

	void removeFile(const QString& path)
	{
		QMutexLocker lock(&state_->mutex);
		state_->files.remove(path);
	}

	/** Requests other than HEAD need "Authorization: Bearer <token>". */
	void setRequiredBearer(QByteArray token)
	{
		QMutexLocker lock(&state_->mutex);
		state_->required_bearer = std::move(token);
	}

	/** While holding, GET replies are parked until releaseHeld(). */
	void setHold(bool hold)
	{
		QMutexLocker lock(&state_->mutex);
		state_->hold = hold;
	}

	int heldCount() const
	{
		QMutexLocker lock(&state_->mutex);
		return state_->held_count;
	}

	void releaseHeld()
	{
		setHold(false);
		QMetaObject::invokeMethod(
			worker_, [worker = worker_] { worker->releaseHeld(); },
			Qt::QueuedConnection);
	}

	QVector<Request> requests() const
	{
		QMutexLocker lock(&state_->mutex);
		return state_->requests;
	}

	qint64 bodyBytesServed() const
	{
		QMutexLocker lock(&state_->mutex);
		qint64 total = 0;
		for (auto const& request : std::as_const(state_->requests))
			total += request.body_bytes;
		return total;
	}

	void clearLog()
	{
		QMutexLocker lock(&state_->mutex);
		state_->requests.clear();
	}

private:
	struct File
	{
		QByteArray content;
		QByteArray etag;
	};

	struct State
	{
		mutable QMutex mutex;
		quint16 port = 0;
		QHash<QString, File> files;
		QByteArray required_bearer;
		bool hold = false;
		int held_count = 0;
		QVector<Request> requests;
	};

	class Worker final : public QObject
	{
	public:
		explicit Worker(std::shared_ptr<State> state)
		 : state_(std::move(state))
		{}

		void listen()
		{
			server_ = new QTcpServer(this);
			server_->listen(QHostAddress::LocalHost);
			{
				QMutexLocker lock(&state_->mutex);
				state_->port = server_->serverPort();
			}
			connect(server_, &QTcpServer::newConnection, this, [this] {
				while (auto* socket = server_->nextPendingConnection())
				{
					connect(socket, &QTcpSocket::readyRead, this, [this, socket] {
						buffers_[socket] += socket->readAll();
						auto const end = buffers_[socket].indexOf("\r\n\r\n");
						if (end < 0)
							return;
						auto const request = buffers_[socket].left(end);
						buffers_[socket].remove(0, end + 4);
						handle(socket, request);
					});
					connect(socket, &QTcpSocket::disconnected, this, [this, socket] {
						buffers_.remove(socket);
						socket->deleteLater();
					});
				}
			});
		}

		void shutdown()
		{
			held_.clear();
			if (server_)
				server_->close();
		}

		void releaseHeld()
		{
			auto held = std::move(held_);
			held_.clear();
			{
				QMutexLocker lock(&state_->mutex);
				state_->held_count = 0;
			}
			for (auto& reply : held)
			{
				if (reply.socket)
					write(reply.socket, reply.bytes);
			}
		}

	private:
		struct Held
		{
			QPointer<QTcpSocket> socket;
			QByteArray bytes;
		};

		static QByteArray header(const QByteArray& request, const QByteArray& name)
		{
			auto const lines = request.split('\n');
			for (auto line : lines)
			{
				line = line.trimmed();
				auto const colon = line.indexOf(':');
				if (colon > 0 && line.left(colon).trimmed().toLower() == name)
					return line.mid(colon + 1).trimmed();
			}
			return {};
		}

		static void write(QTcpSocket* socket, const QByteArray& bytes)
		{
			socket->write(bytes);
			socket->disconnectFromHost();
		}

		void handle(QTcpSocket* socket, const QByteArray& request)
		{
			auto const first = request.left(request.indexOf("\r\n")).split(' ');
			Request logged;
			logged.method = first.value(0);
			logged.path = QString::fromUtf8(first.value(1));
			logged.range = header(request, "range");
			logged.if_range = header(request, "if-range");
			logged.authorization = header(request, "authorization");

			QByteArray status = "404 Not Found";
			QByteArray headers;
			QByteArray body;
			bool hold = false;
			{
				QMutexLocker lock(&state_->mutex);
				auto const file = state_->files.constFind(logged.path);
				if (!state_->required_bearer.isEmpty()
				    && logged.authorization != "Bearer " + state_->required_bearer)
				{
					status = "401 Unauthorized";
				}
				else if (file != state_->files.cend())
				{
					auto const size = qint64(file->content.size());
					headers += "Accept-Ranges: bytes\r\n";
					headers += "Content-Type: application/octet-stream\r\n";
					if (!file->etag.isEmpty())
						headers += "ETag: " + file->etag + "\r\n";
					qint64 first_byte = 0;
					qint64 last_byte = size - 1;
					bool partial = false;
					bool satisfiable = true;
					// If-Range with another entity tag: the whole current file.
					auto const range_applies = logged.if_range.isEmpty()
					                           || (!file->etag.isEmpty() && logged.if_range == file->etag);
					if (range_applies && logged.range.startsWith("bytes="))
					{
						auto const spec = logged.range.mid(6).split('-');
						bool ok_first = false;
						bool ok_last = false;
						first_byte = spec.value(0).toLongLong(&ok_first);
						auto const last = spec.value(1).toLongLong(&ok_last);
						if (!ok_first || spec.size() != 2)
							satisfiable = false;
						else
						{
							if (ok_last)
								last_byte = std::min(last, size - 1);
							partial = true;
							satisfiable = first_byte < size && first_byte <= last_byte;
						}
					}
					if (!satisfiable)
					{
						status = "416 Range Not Satisfiable";
						headers += "Content-Range: bytes */" + QByteArray::number(size) + "\r\n";
					}
					else if (partial)
					{
						status = "206 Partial Content";
						headers += "Content-Range: bytes " + QByteArray::number(first_byte)
						           + '-' + QByteArray::number(last_byte) + '/'
						           + QByteArray::number(size) + "\r\n";
						body = file->content.mid(first_byte, last_byte - first_byte + 1);
					}
					else
					{
						status = "200 OK";
						body = file->content;
					}
				}
				auto const content_length = body.size();
				if (logged.method == "HEAD")
					body.clear();
				logged.body_bytes = body.size();
				headers += "Content-Length: " + QByteArray::number(content_length) + "\r\n";
				hold = state_->hold && logged.method == "GET";
				if (hold)
					++state_->held_count;
				state_->requests.push_back(logged);
			}
			QByteArray const bytes = "HTTP/1.1 " + status + "\r\n" + headers
			                         + "Connection: close\r\n\r\n" + body;
			if (hold)
				held_.push_back({ socket, bytes });
			else
				write(socket, bytes);
		}

		std::shared_ptr<State> state_;
		QTcpServer* server_ = nullptr;
		QHash<QTcpSocket*, QByteArray> buffers_;
		QVector<Held> held_;
	};

	std::shared_ptr<State> state_ = std::make_shared<State>();
	QThread thread_;
	Worker* worker_ = nullptr;
};

#endif
