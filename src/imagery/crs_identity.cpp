/*
 *    Copyright 2026 Ethan O'Connor
 *
 *    This file is part of OpenOrienteering.
 */

#include "imagery/crs_identity.h"

#include <memory>
#include <utility>

#include <QMutex>
#include <QMutexLocker>
#include <QRegularExpression>

namespace OpenOrienteering::imagery {

namespace {

QMutex& resolverMutex()
{
	static QMutex mutex;
	return mutex;
}

std::shared_ptr<const CrsResolver>& resolverStorage()
{
	static std::shared_ptr<const CrsResolver> resolver;
	return resolver;
}

std::shared_ptr<const CrsResolver> currentResolver()
{
	QMutexLocker locker(&resolverMutex());
	return resolverStorage();
}

bool matchesAuthorityCode(const QString& crs, const char* authority)
{
	static const QRegularExpression code_pattern(
		QStringLiteral("^[1-9][0-9]{0,8}$")
	);
	auto const prefix = QLatin1String(authority);
	return crs.size() > prefix.size() + 1
	       && crs.startsWith(prefix)
	       && crs.at(prefix.size()) == QLatin1Char(':')
	       && code_pattern.match(crs.mid(prefix.size() + 1)).hasMatch();
}

bool isEpsgIdentity(const QString& crs)
{
	return matchesAuthorityCode(crs, "EPSG");
}

}  // namespace

void setCrsResolver(CrsResolver resolver)
{
	auto installed = resolver
		? std::make_shared<const CrsResolver>(std::move(resolver))
		: std::shared_ptr<const CrsResolver>();
	QMutexLocker locker(&resolverMutex());
	resolverStorage() = std::move(installed);
}

bool hasCrsResolver()
{
	return bool(currentResolver());
}

QString resolveEsriCrs(const QString& crs)
{
	if (!matchesAuthorityCode(crs, "ESRI"))
		return {};
	auto const resolver = currentResolver();
	if (!resolver)
		return {};
	auto result = (*resolver)(crs);
	// Accept only the documented answers.
	if (result == crs || isEpsgIdentity(result))
		return result;
	return {};
}

bool isSupportedCrsIdentity(const QString& crs)
{
	if (isEpsgIdentity(crs))
		return true;
	// An ESRI identity is retained only when it has no exact EPSG equivalent.
	return matchesAuthorityCode(crs, "ESRI") && resolveEsriCrs(crs) == crs;
}


ScopedCrsResolver::ScopedCrsResolver(CrsResolver resolver)
{
	if (auto const current = currentResolver())
		previous = *current;
	setCrsResolver(std::move(resolver));
}

ScopedCrsResolver::~ScopedCrsResolver()
{
	setCrsResolver(std::move(previous));
}

}  // namespace OpenOrienteering::imagery
