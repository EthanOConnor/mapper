/*
 *    Copyright 2026 Ethan O'Connor
 *
 *    This file is part of OpenOrienteering.
 *
 *    OpenOrienteering is free software: you can redistribute it and/or modify
 *    it under the terms of the GNU General Public License as published by
 *    the Free Software Foundation, either version 3 of the License, or
 *    any later version.
 */

#ifndef OPENORIENTEERING_IMAGERY_CRS_IDENTITY_H
#define OPENORIENTEERING_IMAGERY_CRS_IDENTITY_H

#include <functional>

#include <QString>

namespace OpenOrienteering::imagery {

/**
 * Resolves an authority-qualified CRS identifier which the PROJ-free imagery
 * code cannot interpret on its own, such as "ESRI:102748".
 *
 * The resolver returns:
 *  - "EPSG:<code>" when the CRS is exactly equivalent to a single,
 *    non-deprecated EPSG CRS;
 *  - the input itself when it names a CRS known to the resolver without an
 *    exact EPSG equivalent;
 *  - an empty string when the CRS is unknown.
 *
 * The resolver may be called from any thread.
 */
using CrsResolver = std::function<QString(const QString& crs)>;

/**
 * Installs the process-wide CRS resolver. An empty function uninstalls it.
 *
 * The application installs a PROJ-backed resolver at startup. Without a
 * resolver, the imagery code accepts only EPSG identities.
 */
void setCrsResolver(CrsResolver resolver);

/// Returns true if a CRS resolver is installed.
bool hasCrsResolver();

/**
 * Resolves an "ESRI:<code>" identifier through the installed resolver.
 *
 * Returns "EPSG:<code>" for an exact EPSG equivalent, the identifier itself
 * for a known ESRI CRS without one, or an empty string when the identifier is
 * malformed, unknown, or no resolver is installed.
 */
QString resolveEsriCrs(const QString& crs);

/**
 * Returns true for the CRS identities which imagery sources may carry:
 * "EPSG:<code>", and "ESRI:<code>" which the installed resolver accepts as a
 * CRS without an exact EPSG equivalent.
 */
bool isSupportedCrsIdentity(const QString& crs);


/**
 * Installs a CRS resolver for the lifetime of this object, and restores the
 * previously installed resolver on destruction. Intended for tests.
 */
class ScopedCrsResolver
{
public:
	explicit ScopedCrsResolver(CrsResolver resolver);
	ScopedCrsResolver(const ScopedCrsResolver&) = delete;
	ScopedCrsResolver& operator=(const ScopedCrsResolver&) = delete;
	~ScopedCrsResolver();

private:
	CrsResolver previous;
};

}  // namespace OpenOrienteering::imagery

#endif
