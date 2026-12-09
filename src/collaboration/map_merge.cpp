/*
 *    Copyright 2026 Ethan O'Connor
 *
 *    This file is part of OpenOrienteering.
 */

#include "map_merge.h"

#include <memory>

#include <QCoreApplication>
#include <QFile>
#include <QRegularExpression>
#include <QStringList>

#include "core/map.h"
#include "core/map_part.h"
#include "core/map_view.h"
#include "core/objects/object.h"
#include "core/symbols/symbol.h"
#include "fileformats/xml_file_format_p.h"
#include "templates/template.h"

namespace OpenOrienteering {

namespace {

QString tr(const char *text) {
  return QCoreApplication::translate("OpenOrienteering::MapMerge", text);
}

/// The first <tag …/> or <tag …>…</tag> element of a native file, verbatim.
QString element(const QString &text, const QString &tag) {
  const QRegularExpression pattern(
      QStringLiteral("<%1\\b[^>]*?(?:/>|>.*?</%1>)").arg(tag),
      QRegularExpression::DotMatchesEverythingOption);
  return pattern.match(text).captured(0);
}

struct Blocks {
  QString colors;
  QString symbols;
  QString georeferencing;
  QHash<QString, QString> templates; ///< resource id → element
};

Blocks blocks(const QString &text) {
  Blocks result;
  result.colors = element(text, QStringLiteral("colors"));
  // Hiding or protecting a symbol is display state, not a map change.
  static const QRegularExpression symbol_state(
      QStringLiteral(" is_(?:hidden|protected)=\"[^\"]*\""));
  result.symbols =
      element(text, QStringLiteral("symbols")).remove(symbol_state);
  result.georeferencing = element(text, QStringLiteral("georeferencing"));
  static const QRegularExpression template_element(
      QStringLiteral("<template\\b[^>]*?(?:/>|>.*?</template>)"),
      QRegularExpression::DotMatchesEverythingOption);
  static const QRegularExpression resource(
      QStringLiteral("resource_id=\"([^\"]*)\""));
  auto all = template_element.globalMatch(element(text, QStringLiteral("templates")));
  int anonymous = 0;
  while (all.hasNext()) {
    const auto found = all.next().captured(0);
    auto id = resource.match(found).captured(1);
    // Where each device keeps the file, and whether it is loaded, is local.
    static const QRegularExpression local_state(
        QStringLiteral(" (?:path|relpath|open)=\"[^\"]*\""));
    const auto comparable = QString(found).remove(local_state);
    if (id.isEmpty())
      id = QStringLiteral("#%1").arg(anonymous++);
    result.templates.insert(id, comparable);
  }
  return result;
}

enum class TemplateChange { None, FieldTracksOnly, Other };

TemplateChange templateChange(const Blocks &base, const Blocks &side) {
  bool any = false;
  for (auto it = side.templates.cbegin(); it != side.templates.cend(); ++it) {
    const auto before = base.templates.constFind(it.key());
    if (before != base.templates.cend() && *before == it.value())
      continue;
    any = true;
    // Synchronized GPS tracks: every device adds them for itself on open.
    if (before != base.templates.cend() ||
        !it.key().startsWith(QLatin1String("maphub:field-asset:")))
      return TemplateChange::Other;
  }
  for (auto it = base.templates.cbegin(); it != base.templates.cend(); ++it) {
    if (!side.templates.contains(it.key()))
      return TemplateChange::Other;
  }
  return any ? TemplateChange::FieldTracksOnly : TemplateChange::None;
}

struct Entry {
  const Object *object = nullptr;
  const MapPart *part = nullptr;
};

QHash<QString, Entry> index(const Map &map, QStringList *order = nullptr) {
  QHash<QString, Entry> result;
  for (int p = 0; p < map.getNumParts(); ++p) {
    const auto *part = map.getPart(std::size_t(p));
    for (int i = 0; i < part->getNumObjects(); ++i) {
      const auto *object = part->getObject(i);
      result.insert(object->persistentId(), {object, part});
      if (order)
        order->append(object->persistentId());
    }
  }
  return result;
}

QString symbolId(const Object *object) {
  return object->getSymbol() ? object->getSymbol()->persistentId() : QString{};
}

bool same(const Entry &a, const Entry &b) {
  return a.object->equals(b.object, false) &&
         symbolId(a.object) == symbolId(b.object) &&
         a.part->persistentId() == b.part->persistentId();
}

bool load(const QString &path, Map &map, MapView *view) {
  XMLFileImporter importer(path, &map, view);
  return importer.doImport();
}

QString readText(const QString &path) {
  QFile file(path);
  return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll())
                                        : QString{};
}

MapPart *findPart(Map &map, const QString &id) {
  for (int p = 0; p < map.getNumParts(); ++p) {
    if (map.getPart(std::size_t(p))->persistentId() == id)
      return map.getPart(std::size_t(p));
  }
  return nullptr;
}

/// Part and index of an object in a map that is being edited.
std::pair<MapPart *, int> locate(Map &map, const QString &id) {
  for (int p = 0; p < map.getNumParts(); ++p) {
    auto *part = map.getPart(std::size_t(p));
    for (int i = 0; i < part->getNumObjects(); ++i) {
      if (part->getObject(i)->persistentId() == id)
        return {part, i};
    }
  }
  return {nullptr, -1};
}

const Symbol *findSymbol(const Map &map, const QString &id) {
  if (id.isEmpty())
    return nullptr;
  for (int i = 0; i < map.getNumSymbols(); ++i) {
    if (map.getSymbol(i)->persistentId() == id)
      return map.getSymbol(i);
  }
  return nullptr;
}

MapMergeResult notMergeable(const QString &reason) {
  MapMergeResult result;
  result.outcome = MapMergeResult::Outcome::NotMergeable;
  result.reason = reason;
  return result;
}

} // namespace

MapMergeResult MapMerge::merge(const QString &base_path,
                               const QString &local_path,
                               const QString &remote_path,
                               const QString &merged_path,
                               const QHash<QString, MapMergeSide> &resolutions,
                               const QString &logical_path) {
  const auto base_text = readText(base_path);
  const auto local_text = readText(local_path);
  const auto remote_text = readText(remote_path);
  if (base_text.isEmpty() || local_text.isEmpty() || remote_text.isEmpty())
    return notMergeable(tr("A version to compare could not be read."));

  const auto base_blocks = blocks(base_text);
  const auto local_blocks = blocks(local_text);
  const auto remote_blocks = blocks(remote_text);
  auto settingsChanged = [&base_blocks](const Blocks &side) {
    return side.colors != base_blocks.colors ||
           side.symbols != base_blocks.symbols ||
           side.georeferencing != base_blocks.georeferencing;
  };
  const bool local_settings = settingsChanged(local_blocks);
  const bool remote_settings = settingsChanged(remote_blocks);
  if (local_settings && remote_settings &&
      (local_blocks.colors != remote_blocks.colors ||
       local_blocks.symbols != remote_blocks.symbols ||
       local_blocks.georeferencing != remote_blocks.georeferencing))
    return notMergeable(
        tr("Both devices changed the symbols, colours or georeferencing."));
  const auto local_templates = templateChange(base_blocks, local_blocks);
  const auto remote_templates = templateChange(base_blocks, remote_blocks);

  // The spine is the side whose symbols, colours, georeferencing and
  // templates the merged map keeps; the other side's object changes are
  // replayed onto it.
  bool spine_is_local = local_settings;
  if (!local_settings && !remote_settings)
    spine_is_local = local_templates == TemplateChange::Other &&
                     remote_templates != TemplateChange::Other;
  const auto other_templates = spine_is_local ? remote_templates : local_templates;
  if (other_templates == TemplateChange::Other)
    return notMergeable(tr("Both devices changed the templates."));

  Map base, local, remote;
  MapView local_view(&local), remote_view(&remote);
  if (!load(base_path, base, nullptr) || !load(local_path, local, &local_view) ||
      !load(remote_path, remote, &remote_view))
    return notMergeable(tr("A version to compare could not be loaded."));
  Map &spine = spine_is_local ? local : remote;
  const Map &other = spine_is_local ? remote : local;
  const auto other_side = spine_is_local ? MapMergeSide::Remote : MapMergeSide::Local;

  const auto base_index = index(base);
  QStringList other_order;
  const auto other_index = index(other, &other_order);
  const auto spine_index = index(spine);

  // Files that do not share object identities (for example two copies of a
  // map that predates them) cannot be merged object by object.
  auto shared = [&base_index](const QHash<QString, Entry> &side) {
    int count = 0;
    for (auto it = base_index.cbegin(); it != base_index.cend(); ++it)
      count += side.contains(it.key());
    return count;
  };
  if (!base_index.isEmpty() &&
      (shared(other_index) * 2 < base_index.size() ||
       shared(spine_index) * 2 < base_index.size()))
    return notMergeable(tr("The versions do not share object identities."));

  enum class Action { None, Add, Replace, Delete };
  struct Change {
    QString id;
    Action action = Action::None;
    bool conflict = false;
    MapMergeConflict::Kind kind = MapMergeConflict::Kind::BothChanged;
  };
  QVector<Change> changes;
  int spine_changes = 0;
  for (auto it = spine_index.cbegin(); it != spine_index.cend(); ++it) {
    const auto b = base_index.constFind(it.key());
    if (b == base_index.cend() || !same(*b, *it))
      ++spine_changes;
  }
  for (auto it = base_index.cbegin(); it != base_index.cend(); ++it)
    spine_changes += !spine_index.contains(it.key());

  // Other-side additions in their own order, so new objects keep it.
  QStringList ordered = other_order;
  for (auto it = base_index.cbegin(); it != base_index.cend(); ++it) {
    if (!other_index.contains(it.key()))
      ordered.append(it.key());
  }
  for (const auto &id : std::as_const(ordered)) {
    const auto b = base_index.constFind(id);
    const auto o = other_index.constFind(id);
    const auto s = spine_index.constFind(id);
    const bool in_base = b != base_index.cend();
    const bool in_other = o != other_index.cend();
    const bool in_spine = s != spine_index.cend();
    Change change{id};
    if (in_other && !in_base) {
      if (!in_spine)
        change.action = Action::Add;
    } else if (in_base && !in_other) {
      if (in_spine && same(*s, *b))
        change.action = Action::Delete;
      else if (in_spine) {
        change.action = Action::Delete;
        change.conflict = true;
        change.kind = other_side == MapMergeSide::Remote
                          ? MapMergeConflict::Kind::ChangedLocallyDeletedRemotely
                          : MapMergeConflict::Kind::DeletedLocallyChangedRemotely;
      }
    } else if (in_base && in_other && !same(*o, *b)) {
      if (!in_spine) {
        change.action = Action::Add;
        change.conflict = true;
        change.kind = other_side == MapMergeSide::Remote
                          ? MapMergeConflict::Kind::DeletedLocallyChangedRemotely
                          : MapMergeConflict::Kind::ChangedLocallyDeletedRemotely;
      } else if (same(*s, *b)) {
        change.action = Action::Replace;
      } else if (!same(*s, *o)) {
        change.action = Action::Replace;
        change.conflict = true;
      }
    }
    if (change.action != Action::None)
      changes.append(change);
  }

  MapMergeResult result;
  const int other_changes = int(changes.size());
  result.local_changes = spine_is_local ? spine_changes : other_changes;
  result.remote_changes = spine_is_local ? other_changes : spine_changes;
  // Georeferencing moved under edits from the other side.
  if (other_changes &&
      (spine_is_local ? local_blocks : remote_blocks).georeferencing !=
          base_blocks.georeferencing)
    return notMergeable(
        tr("One device changed the georeferencing while the other edited."));

  for (const auto &change : std::as_const(changes)) {
    if (!change.conflict)
      continue;
    const auto o = other_index.constFind(change.id);
    const auto s = spine_index.constFind(change.id);
    // Describe this device's version when it still exists.
    const auto local_it = spine_is_local ? s : o;
    const auto &local_index = spine_is_local ? spine_index : other_index;
    const auto *local_entry = local_it != local_index.cend() ? &*local_it
                              : s != spine_index.cend()      ? &*s
                                                             : &*o;
    MapMergeConflict conflict;
    conflict.id = change.id;
    conflict.kind = change.kind;
    conflict.symbol_name = local_entry->object->getSymbol()
                               ? local_entry->object->getSymbol()->getPlainTextName()
                               : QString{};
    conflict.part_name = local_entry->part->getName();
    if (!resolutions.contains(change.id))
      result.conflicts.append(conflict);
  }
  if (!result.conflicts.isEmpty()) {
    result.outcome = MapMergeResult::Outcome::Conflicts;
    return result;
  }

  // Replay the other side's changes onto the spine.
  for (const auto &change : std::as_const(changes)) {
    if (change.conflict && resolutions.value(change.id) != other_side)
      continue; // keep the spine's version
    if (change.action == Action::Delete) {
      const auto [part, position] = locate(spine, change.id);
      if (part)
        part->deleteObject(position);
      continue;
    }
    const auto &o = other_index[change.id];
    const auto *symbol = findSymbol(spine, symbolId(o.object));
    if (!symbol && o.object->getSymbol())
      return notMergeable(
          tr("An edited object uses a symbol the other device deleted."));
    auto *part = findPart(spine, o.part->persistentId());
    if (!part) {
      part = new MapPart(o.part->getName(), &spine, o.part->persistentId());
      spine.addPart(part, std::size_t(spine.getNumParts()));
    }
    int position = -1;
    if (change.action == Action::Replace) {
      const auto [old_part, old_position] = locate(spine, change.id);
      if (old_part) {
        old_part->deleteObject(old_position);
        if (old_part == part)
          position = old_position;
      }
    }
    if (position < 0) {
      // After the object that precedes it on the other side, if present.
      const auto at = other_order.indexOf(change.id);
      for (int i = at - 1; i >= 0 && position < 0; --i) {
        const auto [before_part, before_position] = locate(spine, other_order[i]);
        if (before_part == part)
          position = before_position + 1;
        if (other_index[other_order[i]].part != o.part)
          break;
      }
      if (position < 0)
        position = part->getNumObjects();
    }
    auto *copy = o.object->duplicate();
    copy->setSymbol(symbol, true);
    part->addObject(copy, position);
  }

  // Map parts renamed on the other side only.
  for (int p = 0; p < other.getNumParts(); ++p) {
    const auto *renamed = other.getPart(std::size_t(p));
    const MapPart *before = findPart(base, renamed->persistentId());
    auto *target = findPart(spine, renamed->persistentId());
    if (before && target && renamed->getName() != before->getName() &&
        target->getName() == before->getName())
      target->setName(renamed->getName());
  }

  // This device's view: its own template visibility, matched by identity.
  auto &spine_view = spine_is_local ? local_view : remote_view;
  if (!spine_is_local) {
    for (int i = 0; i < spine.getNumTemplates(); ++i) {
      auto *target = spine.getTemplate(i);
      for (int j = 0; j < local.getNumTemplates(); ++j) {
        const auto *mine = local.getTemplate(j);
        if (!target->resourceIdentity().isEmpty() &&
            mine->resourceIdentity() == target->resourceIdentity()) {
          spine_view.setTemplateVisibility(target, local_view.getTemplateVisibility(mine));
          break;
        }
      }
    }
  }

  // Written for where the map lives, so relative template paths hold.
  QFile output(merged_path);
  if (!output.open(QIODevice::WriteOnly))
    return notMergeable(tr("The merged map could not be saved."));
  XMLFileExporter exporter(logical_path.isEmpty() ? merged_path : logical_path,
                           &spine, &spine_view);
  exporter.setDevice(&output);
  if (!exporter.doExport() || !output.flush())
    return notMergeable(tr("The merged map could not be saved."));
  output.close();
  result.outcome = MapMergeResult::Outcome::Merged;
  return result;
}

} // namespace OpenOrienteering
