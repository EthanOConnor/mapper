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

#include "gui/imagery/imagery_source_model.h"

#include <algorithm>

#include <QCoreApplication>
#include <QIcon>
#include <QPalette>
#include <QStringList>
#include <QUrl>

#include "gui/action_icon.h"

namespace OpenOrienteering {

namespace {

QString displayOrigin(QString value)
{
	auto url = QUrl(value);
	if (!url.isValid() || url.scheme().isEmpty())
		return value;
	url.setUserName(QString {});
	url.setPassword(QString {});
	url.setQuery(QString {});
	url.setFragment(QString {});
	return url.toDisplayString(QUrl::RemovePassword);
}

QString plainTextToolTip(const QString& value)
{
	auto escaped = value.toHtmlEscaped();
	escaped.replace(
		QLatin1Char('\n'),
		QStringLiteral("<br>"));
	return QStringLiteral("<qt>%1</qt>").arg(escaped);
}

}  // namespace

struct ImagerySourceModel::Node
{
	NodeType type = NodeType::Catalog;
	Node* parent = nullptr;
	int row = 0;
	QString name;
	QString tooltip;
	QString search_text;
	QString status;
	bool supported = true;
	std::optional<imagery::ImagerySourceHandle> handle;
	int vector_index = -1;
	std::vector<std::unique_ptr<Node>> children;
};


ImagerySourceModel::ImagerySourceModel(
	imagery::ImageryCatalogRepository& repository,
	QObject* parent)
 : QAbstractItemModel(parent)
 , repository_(repository)
{
	connect(
		&repository_,
		&imagery::ImageryCatalogRepository::snapshotChanged,
		this,
		[this] { rebuild(); });
	rebuild();
}


ImagerySourceModel::~ImagerySourceModel() = default;


void ImagerySourceModel::rebuild()
{
	beginResetModel();
	snapshot_ = repository_.snapshot();
	roots_.clear();
	std::unique_ptr<Node> map_hub;
	if (snapshot_)
	{
		roots_.reserve(snapshot_->catalogs.size() + 1);
		for (auto const& installed : snapshot_->catalogs)
		{
			auto catalog = std::make_unique<Node>();
			catalog->type = NodeType::Catalog;
			catalog->row = int(roots_.size());
			catalog->name =
				installed.read_result.catalog.name.isEmpty()
					? installed.read_result.catalog.id
					: installed.read_result.catalog.name;
			catalog->status = tr("Revision %1 · %n source(s)", nullptr,
			                     installed.read_result.catalog.sources.size())
				.arg(installed.read_result.catalog.revision);
			catalog->tooltip = tr("%1\nInstalled from %2")
				.arg(
					installed.read_result.catalog.id,
					displayOrigin(installed.state.origin));
			catalog->search_text =
				catalog->name + QLatin1Char(' ')
				+ installed.read_result.catalog.id + QLatin1Char(' ')
				+ installed.read_result.catalog.description;

			for (qsizetype source_index = 0;
			     source_index
			       < installed.read_result.catalog.sources.size();
			     ++source_index)
			{
				auto const& definition =
					installed.read_result.catalog.sources.at(
						source_index);
				auto source = std::make_unique<Node>();
				source->type = NodeType::Source;
				source->parent = catalog.get();
				source->row = int(catalog->children.size());
				source->name = definition.metadata.name.isEmpty()
					? definition.metadata.id
					: definition.metadata.name;
				if (source->name.isEmpty())
				{
					source->name = tr("Invalid source %1")
						.arg(source_index + 1);
				}
				source->supported =
					definition.valid && definition.supported
					&& definition.resolved_source.has_value();
				auto const use_index_identity =
					!definition.valid
					|| definition.metadata.id.isEmpty();
				source->handle = imagery::ImagerySourceHandle {
					installed.read_result.catalog.id,
					use_index_identity
						? QString {}
						: definition.metadata.id,
					installed.state.sha256,
					use_index_identity
						? int(source_index)
						: -1,
				};
				source->search_text =
					source->name + QLatin1Char(' ')
					+ definition.metadata.id + QLatin1Char(' ')
					+ definition.metadata.description + QLatin1Char(' ')
					+ imagery::categoryName(
						definition.metadata.category);
				if (source->supported)
				{
					auto const& resolved =
						*definition.resolved_source;
					source->status = tr("%1 · zoom %2–%3")
						.arg(
							resolved.tile_matrix_set.crs)
						.arg(resolved.min_zoom)
						.arg(resolved.max_zoom);
					source->tooltip =
						definition.metadata.description;
				}
				else
				{
					source->status = tr("Not supported");
					QStringList reasons =
						definition.unsupported_capabilities;
					for (auto const& diagnostic
					     : installed.read_result.diagnostics)
					{
						if (diagnostic.source_index
						      == source->row
						    && (diagnostic.kind
						          == imagery::OicDiagnosticKind::
							         UnsupportedSource
						        || diagnostic.kind
						          == imagery::OicDiagnosticKind::
							         SourceError))
						{
							reasons.push_back(
								diagnostic.message);
						}
					}
					reasons.removeDuplicates();
					source->tooltip = reasons.isEmpty()
						? tr("This source cannot be used by this build.")
						: reasons.join(QLatin1Char('\n'));
				}
				catalog->children.push_back(std::move(source));
			}
			std::stable_sort(
				catalog->children.begin(),
				catalog->children.end(),
				[](auto const& left, auto const& right) {
					return QString::localeAwareCompare(
						left->name,
						right->name) < 0;
				});
			for (int row = 0;
			     row < int(catalog->children.size());
			     ++row)
				catalog->children[row]->row = row;
			if (installed.read_result.catalog.id.startsWith(
				    QLatin1String("org.cascadeoc.maphub.")))
			{
				if (!map_hub)
				{
					map_hub = std::make_unique<Node>();
					map_hub->type = NodeType::Provider;
					map_hub->name = tr("Map Studio");
					map_hub->status = tr("Authorized online imagery");
					map_hub->tooltip = tr(
						"Imagery available through your connected Map Hub account.");
					map_hub->search_text = tr("Map Studio authorized online imagery");
				}
				catalog->parent = map_hub.get();
				catalog->row = int(map_hub->children.size());
				map_hub->children.push_back(std::move(catalog));
			}
			else
			{
				catalog->row = int(roots_.size());
				roots_.push_back(std::move(catalog));
			}
		}
	}
	if (!vector_layers_.isEmpty())
	{
		if (!map_hub)
		{
			map_hub = std::make_unique<Node>();
			map_hub->type = NodeType::Provider;
			map_hub->name = tr("Map Studio");
			map_hub->status = tr("Authorized online imagery");
			map_hub->search_text = tr("Map Studio authorized online imagery");
		}
		auto vectors = std::make_unique<Node>();
		vectors->type = NodeType::Catalog;
		vectors->parent = map_hub.get();
		vectors->row = int(map_hub->children.size());
		vectors->name = tr("Vector layers");
		vectors->status = tr("%n layer(s)", nullptr, int(vector_layers_.size()));
		vectors->tooltip = tr("FlatGeobuf vector data, read in its own coordinate reference system.");
		vectors->search_text = tr("Map Studio vector layers");
		for (int index = 0; index < int(vector_layers_.size()); ++index)
		{
			auto const& layer = vector_layers_.at(index);
			auto item = std::make_unique<Node>();
			item->type = NodeType::VectorLayer;
			item->parent = vectors.get();
			item->name = layer.name;
			item->status = layer.status;
			item->tooltip = layer.description;
			item->search_text = layer.name + QLatin1Char(' ') + layer.description;
			item->vector_index = index;
			vectors->children.push_back(std::move(item));
		}
		std::stable_sort(
			vectors->children.begin(),
			vectors->children.end(),
			[](auto const& left, auto const& right) {
				return QString::localeAwareCompare(left->name, right->name) < 0;
			});
		for (int row = 0; row < int(vectors->children.size()); ++row)
			vectors->children[row]->row = row;
		map_hub->children.push_back(std::move(vectors));
	}
	if (map_hub)
	{
		for (auto& root : roots_)
			++root->row;
		map_hub->row = 0;
		roots_.insert(roots_.begin(), std::move(map_hub));
	}
	endResetModel();
}


void ImagerySourceModel::setVectorLayers(QVector<VectorLayer> layers)
{
	vector_layers_ = std::move(layers);
	rebuild();
}


std::optional<ImagerySourceModel::VectorLayer>
ImagerySourceModel::vectorLayer(const QModelIndex& index) const
{
	auto* item = node(index);
	if (!item || item->type != NodeType::VectorLayer
	    || item->vector_index < 0 || item->vector_index >= vector_layers_.size())
		return std::nullopt;
	return vector_layers_.at(item->vector_index);
}


ImagerySourceModel::Node* ImagerySourceModel::node(
	const QModelIndex& index) const
{
	return index.isValid()
		? static_cast<Node*>(index.internalPointer())
		: nullptr;
}


QModelIndex ImagerySourceModel::index(
	int row,
	int column,
	const QModelIndex& parent) const
{
	if (column != 0 || row < 0)
		return {};
	auto* parent_node = node(parent);
	if (!parent_node)
	{
		if (row >= int(roots_.size()))
			return {};
		return createIndex(row, column, roots_[row].get());
	}
	if (parent_node->type == NodeType::Source
	    || row >= int(parent_node->children.size()))
		return {};
	return createIndex(
		row,
		column,
		parent_node->children[row].get());
}


QModelIndex ImagerySourceModel::parent(
	const QModelIndex& child) const
{
	auto* child_node = node(child);
	if (!child_node || !child_node->parent)
		return {};
	auto* parent_node = child_node->parent;
	return createIndex(
		parent_node->row,
		0,
		parent_node);
}


int ImagerySourceModel::rowCount(
	const QModelIndex& parent) const
{
	auto* parent_node = node(parent);
	if (!parent_node)
		return int(roots_.size());
	return parent_node->type == NodeType::Source
		? 0
		: int(parent_node->children.size());
}


int ImagerySourceModel::columnCount(
	const QModelIndex&) const
{
	return 1;
}


QVariant ImagerySourceModel::data(
	const QModelIndex& index,
	int role) const
{
	auto* item = node(index);
	if (!item)
		return {};
	switch (role)
	{
	case Qt::DisplayRole:
		return item->name;
	case Qt::ToolTipRole:
		return plainTextToolTip(item->tooltip);
	case Qt::DecorationRole:
		if (item->type == NodeType::VectorLayer)
			return ActionIcon::fromName(u"image");
		if (item->type != NodeType::Source)
			return ActionIcon::fromName(u"folder");
		return item->supported
			? ActionIcon::fromName(u"image")
			: ActionIcon::fromName(u"warning");
	case NodeTypeRole:
		return int(item->type);
	case SourceHandleRole:
		return item->handle
			? QVariant::fromValue(*item->handle)
			: QVariant {};
	case SupportedRole:
		return item->supported;
	case SearchTextRole:
		return item->search_text;
	case StatusTextRole:
		return item->status;
	case Qt::ForegroundRole:
		if (!item->supported
		    && item->type == NodeType::Source)
			return QPalette().brush(
				QPalette::Disabled,
				QPalette::Text);
		break;
	default:
		break;
	}
	return {};
}


Qt::ItemFlags ImagerySourceModel::flags(
	const QModelIndex& index) const
{
	auto* item = node(index);
	if (!item)
		return Qt::NoItemFlags;
	return Qt::ItemIsEnabled | Qt::ItemIsSelectable;
}


std::optional<imagery::ImagerySourceHandle>
ImagerySourceModel::sourceHandle(
	const QModelIndex& index) const
{
	auto* item = node(index);
	return item ? item->handle : std::nullopt;
}


QModelIndex ImagerySourceModel::indexForHandle(
	const imagery::ImagerySourceHandle& handle) const
{
	for (auto const& root : roots_)
	{
		auto const found = indexForHandle(*root, handle);
		if (found.isValid())
			return found;
	}
	return {};
}


QModelIndex ImagerySourceModel::indexForHandle(
	const Node& parent,
	const imagery::ImagerySourceHandle& handle) const
{
	for (auto const& child : parent.children)
	{
		if (child->handle && *child->handle == handle)
			return createIndex(child->row, 0, child.get());
		auto const found = indexForHandle(*child, handle);
		if (found.isValid())
			return found;
	}
	return {};
}

}  // namespace OpenOrienteering
