/*
 *    Copyright 2026 Ethan O'Connor
 *
 *    This file is part of OpenOrienteering.
 */

#ifndef OPENORIENTEERING_MAP_MERGE_H
#define OPENORIENTEERING_MAP_MERGE_H

#include <QHash>
#include <QString>
#include <QVector>

namespace OpenOrienteering {

enum class MapMergeSide { Local, Remote };

struct MapMergeConflict {
  enum class Kind {
    BothChanged,              ///< Both devices changed the object differently.
    ChangedLocallyDeletedRemotely,
    DeletedLocallyChangedRemotely,
  };
  QString id;          ///< The object's persistent id.
  Kind kind = Kind::BothChanged;
  QString symbol_name; ///< From the version still present, local first.
  QString part_name;
};

struct MapMergeResult {
  enum class Outcome {
    Merged,       ///< The merged map was written.
    Conflicts,    ///< Some objects need a choice; nothing was written.
    NotMergeable, ///< Only a whole-file choice is safe; see reason.
  };
  Outcome outcome = Outcome::NotMergeable;
  QVector<MapMergeConflict> conflicts;
  QString reason;
  int local_changes = 0;  ///< Objects this device changed since the base.
  int remote_changes = 0; ///< Objects the other device changed.
};

/**
 * Three-way merge of native .omap files by persistent object identity.
 *
 * Objects (and new map parts) changed on only one side are combined; an
 * object both sides changed differently is a conflict, settled by
 * `resolutions` (keyed by object id). Symbols, colours, georeferencing and
 * templates are taken whole from whichever side changed them. When both did,
 * when georeferencing moved under edited objects, or when the files do not
 * share object identities, the result is NotMergeable.
 *
 * The merged file is written as if saved at logical_path (the open map's
 * location), so relative template paths stay right; view state and template
 * visibility are this device's.
 */
class MapMerge {
public:
  static MapMergeResult
  merge(const QString &base_path, const QString &local_path,
        const QString &remote_path, const QString &merged_path,
        const QHash<QString, MapMergeSide> &resolutions = {},
        const QString &logical_path = {});
};

} // namespace OpenOrienteering

#endif
