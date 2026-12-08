/*
 *    Copyright 2026 Ethan O'Connor
 *
 *    This file is part of OpenOrienteering.
 */

#ifndef OPENORIENTEERING_MAP_HUB_IMAGERY_CATALOG_H
#define OPENORIENTEERING_MAP_HUB_IMAGERY_CATALOG_H

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <QUrl>
#include <QVector>

#include "imagery/imagery_catalog_repository.h"

namespace OpenOrienteering {

struct MapHubImageryCatalogResult {
  QString catalog_id;
  int installed_sources = 0;
  imagery::ImageryCatalogRepository::OperationId operation_id = 0;
  QString error;

  explicit operator bool() const { return error.isEmpty(); }
};

struct MapHubImageryCatalogBatchResult {
  QVector<imagery::ImageryCatalogRepository::OperationId> operation_ids;
  int installed_sources = 0;
  QString error;

  explicit operator bool() const { return error.isEmpty(); }
};

/**
 * A Map Studio vector template (G16b): one FlatGeobuf file in its native
 * CRS, read through /vsimapper/.
 */
struct MapStudioVectorLayer {
  QString id;
  QString title;
  QString map_id;
  QString description;
  QString attribution;
  QUrl url;
  QString crs;
  QString geometry_type;
  qint64 size_bytes = 0;
  qint64 feature_count = -1;
};

/**
 * Converts a trusted project manifest's raster layers into an immutable OIC
 * catalog snapshot used by the tiled-imagery subsystem.
 */
class MapHubImageryCatalog {
public:
  static QJsonObject catalogDocument(const QJsonObject &manifest,
                                     const QString &manifest_url,
                                     QString *error = nullptr);
  static MapHubImageryCatalogResult install(const QJsonObject &manifest,
                                            const QString &manifest_url,
                                            imagery::ImageryCatalogRepository *repository = nullptr);
  /**
   * Converts a Cascade Map Studio API v2 template into the tile-layer object
   * that catalogDocument() validates. Club-wide templates (no map_id) have
   * no project_id.
   */
  static QJsonObject tileLayerFromMapStudioTemplate(const QJsonObject &map_studio_template);

  /** A project manifest for one Map Studio map and its templates. */
  static QJsonObject manifestFromMapStudio(const QJsonObject &map, const QJsonArray &templates);

  /**
   * An account imagery catalog from all Map Studio templates, for
   * installAuthorizedCatalog(). map_titles maps map ids to titles.
   */
  static QJsonObject accountCatalogFromMapStudio(
      const QJsonArray &templates, const QHash<QString, QString> &map_titles);

  /**
   * The vector templates of an `include=vector` listing whose file is a
   * credential-free endpoint on the exact origin of server_url. Raster and
   * unusable templates are skipped.
   *
   * Vector layers are not part of the OIC imagery catalog, which holds
   * raster tile sources only.
   */
  static QVector<MapStudioVectorLayer> vectorLayersFromMapStudio(
      const QJsonArray &templates, const QString &server_url);

  static MapHubImageryCatalogBatchResult installAuthorizedCatalog(
      const QJsonObject &catalog, const QString &catalog_url,
      imagery::ImageryCatalogRepository *repository = nullptr);
};

} // namespace OpenOrienteering

#endif
