/*
 *    Copyright 2026 Ethan O'Connor
 *
 *    This file is part of OpenOrienteering.
 */

#include "map_hub_dialog.h"

#include <algorithm>
#include <functional>
#include <utility>

#include <QAbstractItemView>
#include <QComboBox>
#include <QCommandLinkButton>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QHash>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMenu>
#include <QMessageBox>
#include <QSysInfo>
#include <QPalette>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollArea>
#include <QScroller>
#include <QScrollerProperties>
#include <QSettings>
#include <QSize>
#include <QSizePolicy>
#include <QSpinBox>
#include <QStackedWidget>
#include <QStandardPaths>
#include <QStringList>
#include <QTabBar>
#include <QTabWidget>
#include <QTimer>
#include <QToolButton>
#include <QTreeWidget>
#include <QTreeWidgetItemIterator>
#include <QUuid>
#include <QVBoxLayout>
#include <QVector>

#include "collaboration/managed_map_workspace.h"
#include "collaboration/map_hub_api_client.h"
#include "collaboration/map_hub_credentials.h"
#include "collaboration/map_hub_device_authorization.h"
#include "collaboration/map_hub_imagery_catalog.h"
#include "collaboration/map_hub_read_only_document.h"
#include "collaboration/map_hub_workspace.h"
#include "core/document_path.h"
#include "gui/action_icon.h"
#include "gui/main_window.h"
#include "gui/util_gui.h"
#include "imagery/tile_network_manager.h"
#include "settings.h"

namespace OpenOrienteering {

namespace {

constexpr int id_role = Qt::UserRole;
constexpr int item_kind_role = Qt::UserRole + 1;
constexpr int title_role = Qt::UserRole + 2;
constexpr int has_revision_role = Qt::UserRole + 3;
/** "" (unclaimed), "mine" or "other". */
constexpr int claim_state_role = Qt::UserRole + 4;

const QString default_server_url = QStringLiteral("https://mapstudio.zudark.net");
/** The retired Map Hub host. Its users must reconnect to Map Studio. */
const QString retired_map_hub_host = QStringLiteral("maps.zudark.net");

QString safeFileName(QString title) {
  title.replace(QRegularExpression(QStringLiteral("[^\\p{L}\\p{N}._ -]+")),
                QStringLiteral("-"));
  title = title.simplified();
  if (title.isEmpty() || title == QLatin1String(".") ||
      title == QLatin1String(".."))
    return QStringLiteral("connected-map");
  // Leave room for stable IDs, revision numbers, and collision suffixes even
  // when every Unicode code point occupies four UTF-8 bytes.
  if (title.size() > 44)
    title.truncate(44);
  return title;
}

QString shortStableId(QString id) {
  id.remove(QLatin1Char('-'));
  id.remove(QLatin1Char('{'));
  id.remove(QLatin1Char('}'));
  return id.left(12).toLower();
}

bool validSha256(const QString &value) {
  static const QRegularExpression pattern(QStringLiteral("^[0-9a-f]{64}$"));
  return pattern.match(value).hasMatch();
}

QString readOnlyDestination(const QString &server, const QString &map_title,
                            const QString &map_id, const QString &revision_id,
                            int revision_number, const QString &extension) {
  const auto server_key = QString::fromLatin1(
      QCryptographicHash::hash(server.toUtf8(), QCryptographicHash::Sha256)
          .toHex()
          .left(16));
  auto directory =
      QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation))
          .filePath(QStringLiteral("map-hub-library/%1/%2/%3")
                        .arg(server_key, shortStableId(map_id),
                             shortStableId(revision_id)));
  if (!QDir().mkpath(directory))
    return {};
  return QDir(directory).filePath(QStringLiteral("%1-r%2.%3")
                                      .arg(safeFileName(map_title))
                                      .arg(revision_number)
                                      .arg(extension));
}

/** The templates of one map plus the club-wide ones. */
QString templatesManifestUrl(const QString &server, const QString &map_id) {
  auto url = QUrl::fromUserInput(server).adjusted(QUrl::StripTrailingSlash);
  url.setPath(QStringLiteral("/api/v2/templates"));
  url.setQuery(QStringLiteral("map_id=%1").arg(map_id));
  url.setFragment(QString{});
  return url.toString(QUrl::FullyEncoded);
}

/** The venue a map is grouped under: venue_name, else region, else empty. */
QString mapGroup(const QJsonObject &map) {
  auto group = map.value(QStringLiteral("venue_name")).toString().trimmed();
  if (group.isEmpty())
    group = map.value(QStringLiteral("region")).toString().trimmed();
  return group;
}

QString formatTimestamp(const QString &iso) {
  auto value = QDateTime::fromString(iso, Qt::ISODateWithMs);
  if (!value.isValid())
    value = QDateTime::fromString(iso, Qt::ISODate);
  if (!value.isValid())
    return iso;
  return QLocale().toString(value.toLocalTime(), QLocale::ShortFormat);
}

/** 0 for empty text, -1 for text that is not an EPSG code. */
int parseEpsg(const QString &text) {
  const auto trimmed = text.trimmed();
  if (trimmed.isEmpty())
    return 0;
  static const QRegularExpression pattern(
      QStringLiteral("^(?:EPSG:)?([0-9]{4,6})$"),
      QRegularExpression::CaseInsensitiveOption);
  const auto match = pattern.match(trimmed);
  return match.hasMatch() ? match.captured(1).toInt() : -1;
}

#if defined(MAPPER_MOBILE)
void configureMobileLibraryTree(QTreeWidget *tree) {
  tree->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
  tree->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
  tree->viewport()->setAutoFillBackground(true);

  QScroller::grabGesture(tree->viewport(), QScroller::TouchGesture);
  auto *scroller = QScroller::scroller(tree->viewport());
  auto properties = scroller->scrollerProperties();
  properties.setScrollMetric(QScrollerProperties::FrameRate,
                             QScrollerProperties::Fps60);
  properties.setScrollMetric(QScrollerProperties::MaximumVelocity, 0.22);
  properties.setScrollMetric(QScrollerProperties::AcceleratingFlickMaximumTime,
                             0.0);
  properties.setScrollMetric(QScrollerProperties::HorizontalOvershootPolicy,
                             QScrollerProperties::OvershootAlwaysOff);
  scroller->setScrollerProperties(properties);
}

void refreshMobileLibraryTree(QTreeWidget *tree) {
  tree->doItemsLayout();
  tree->updateGeometry();
  tree->viewport()->updateGeometry();
  tree->viewport()->update();
}
#endif

/** The fields of POST /api/v2/maps, plus the local symbol standard. */
class ConnectedMapDialog final : public QDialog {
public:
  explicit ConnectedMapDialog(const QJsonArray &maps, QWidget *parent)
      : QDialog(parent), title(new QLineEdit(this)), venue(new QComboBox(this)),
        region(new QComboBox(this)), crs(new QLineEdit(this)),
        scale(new QSpinBox(this)), standard(new QLineEdit(this)) {
    setWindowTitle(tr("New map"));
#if defined(MAPPER_MOBILE)
    if (parent) {
      setAttribute(Qt::WA_WindowPropagation);
      resize(parent->size());
    }
    auto mobile_font = font();
    mobile_font.setPointSizeF(16.0);
    setFont(mobile_font);
    setStyleSheet(QStringLiteral(
        "QDialog { background: palette(window); }"
        "QLineEdit, QComboBox, QSpinBox { background: "
        "palette(base); border: 1px solid palette(midlight); "
        "border-radius: 8px; padding: 6px 8px; }"
        "QLabel#connectedMapSection { color: palette(window-text); "
        "padding-top: 12px; }"
        "QPushButton#connectedMapPrimary { background: palette(button); "
        "color: palette(button-text); border: 2px solid palette(accent); border-radius: 12px; "
        "padding: 10px 14px; }"));
#else
    resize(560, 420);
#endif
    auto *form_widget = new QWidget(this);
    auto *form = new QFormLayout(form_widget);
#if defined(MAPPER_MOBILE)
    form->setRowWrapPolicy(QFormLayout::WrapAllRows);
#endif
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
#if defined(MAPPER_MOBILE)
    auto add_section = [form](const QString &text) {
      auto *heading = new QLabel(text);
      auto font = heading->font();
      font.setBold(true);
      font.setPointSizeF(font.pointSizeF() * 1.2);
      heading->setFont(font);
      heading->setObjectName(QStringLiteral("connectedMapSection"));
      form->addRow(heading);
    };
    auto *intro = new QLabel(
        tr("Create the map on Map Studio, claim it for updating, and create "
           "its local .omap file as one guided setup."),
        form_widget);
    intro->setWordWrap(true);
    intro->setStyleSheet(QStringLiteral("color: palette(window-text);"));
    form->addRow(intro);
    add_section(tr("Map"));
#endif
    form->addRow(tr("Map name:"), title);

    QStringList venue_names;
    QStringList region_names;
    for (const auto value : maps) {
      const auto map = value.toObject();
      const auto venue_name =
          map.value(QStringLiteral("venue_name")).toString().trimmed();
      const auto region_name =
          map.value(QStringLiteral("region")).toString().trimmed();
      if (!venue_name.isEmpty() && !venue_names.contains(venue_name))
        venue_names.append(venue_name);
      if (!region_name.isEmpty() && !region_names.contains(region_name))
        region_names.append(region_name);
    }
    const auto locale_less = [](const QString &a, const QString &b) {
      return a.localeAwareCompare(b) < 0;
    };
    std::sort(venue_names.begin(), venue_names.end(), locale_less);
    std::sort(region_names.begin(), region_names.end(), locale_less);
    venue->setEditable(true);
    venue->addItems(venue_names);
    venue->setCurrentText(QString{});
    venue->lineEdit()->setPlaceholderText(tr("Optional"));
    form->addRow(tr("Venue:"), venue);
    region->setEditable(true);
    region->addItems(region_names);
    region->setCurrentText(QString{});
    region->lineEdit()->setPlaceholderText(tr("Optional"));
    form->addRow(tr("Region:"), region);

#if defined(MAPPER_MOBILE)
    add_section(tr("Technical target"));
#endif
    crs->setPlaceholderText(QStringLiteral("EPSG:6596"));
    form->addRow(tr("Target CRS:"), crs);
    scale->setRange(100, 1000000);
    scale->setValue(10000);
    scale->setSingleStep(500);
    form->addRow(tr("Map scale:"), scale);
    standard->setPlaceholderText(QStringLiteral("ISOM 2017-2"));
    form->addRow(tr("Symbol standard:"), standard);
#if defined(MAPPER_MOBILE)
    for (auto *widget : findChildren<QLineEdit *>())
      widget->setMinimumHeight(42);
    for (auto *widget : findChildren<QComboBox *>())
      widget->setMinimumHeight(42);
#endif
    auto *note = new QLabel(
        tr("Map Studio creates the map and claims it for you before Mapper "
           "creates the local .omap file. Publish its first revision from "
           "the File menu."),
        this);
    note->setWordWrap(true);
#if defined(MAPPER_MOBILE)
    note->setStyleSheet(QStringLiteral("color: palette(window-text);"));
#endif
    form->addRow(note);
    auto *buttons = new QDialogButtonBox(
        QDialogButtonBox::Cancel | QDialogButtonBox::Ok, this);
#if defined(MAPPER_MOBILE)
    buttons->button(QDialogButtonBox::Ok)->setText(tr("Create on Map Studio"));
    buttons->button(QDialogButtonBox::Ok)->setMinimumHeight(44);
    buttons->button(QDialogButtonBox::Ok)
        ->setObjectName(QStringLiteral("connectedMapPrimary"));
#endif
    connect(buttons, &QDialogButtonBox::accepted, this, [this] {
      if (title->text().trimmed().isEmpty()) {
        QMessageBox::warning(this, tr("New map"), tr("Enter a map name."));
        return;
      }
      if (parseEpsg(crs->text()) < 0) {
        QMessageBox::warning(this, tr("New map"),
                             tr("Enter the target CRS as an EPSG code, for "
                                "example EPSG:6596, or leave it empty."));
        return;
      }
      accept();
    });
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    auto *layout = new QVBoxLayout(this);
    auto *scroll = new QScrollArea(this);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
#if defined(MAPPER_MOBILE)
    scroll->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
#endif
    QScroller::grabGesture(scroll->viewport(), QScroller::TouchGesture);
    scroll->setWidget(form_widget);
    layout->addWidget(scroll, 1);
    layout->addWidget(buttons);

#if defined(MAPPER_MOBILE)
    Util::keepStyleSheetsSynchronizedWithPalette(this);
#endif
  }

  /** The body of POST /api/v2/maps. */
  QJsonObject payload() const {
    QJsonObject result{
        {QStringLiteral("title"), mapTitle()},
        {QStringLiteral("scale"), scale->value()},
    };
    const auto venue_name = venue->currentText().trimmed();
    if (!venue_name.isEmpty())
      result.insert(QStringLiteral("venue_name"), venue_name);
    const auto region_name = region->currentText().trimmed();
    if (!region_name.isEmpty())
      result.insert(QStringLiteral("region"), region_name);
    const auto epsg = parseEpsg(crs->text());
    if (epsg > 0)
      result.insert(QStringLiteral("canonical_epsg"), epsg);
    return result;
  }

  QString mapTitle() const { return title->text().trimmed(); }

  /** What the local map is created with. */
  ManagedMapWorkspace workspaceDefaults() const {
    ManagedMapWorkspace defaults;
    defaults.project_title = mapTitle();
    const auto epsg = parseEpsg(crs->text());
    if (epsg > 0)
      defaults.target_crs = QStringLiteral("EPSG:%1").arg(epsg);
    defaults.target_scale = scale->value();
    defaults.symbol_standard = standard->text().trimmed();
    return defaults;
  }

private:
  QLineEdit *title;
  QComboBox *venue;
  QComboBox *region;
  QLineEdit *crs;
  QSpinBox *scale;
  QLineEdit *standard;
};

} // namespace

MapHubDialog::MapHubDialog(MainWindow *window)
    : QDialog(window), window(window), client(nullptr),
      pages(new QStackedWidget(this)), first_use_page(new QWidget(this)),
      library_page(new QWidget(this)),
      first_use_status(new QLabel(first_use_page)),
      first_use_server(new QLineEdit(first_use_page)),
      first_use_workspace(new QLineEdit(first_use_page)),
      first_use_token(new QLineEdit(first_use_page)),
      first_use_account_tabs(new QTabWidget(first_use_page)),
      first_use_browse(new QPushButton(tr("Choose…"), first_use_page)),
      connect_button(
          new QPushButton(tr("Connect and open Map Studio"), first_use_page)),
      connection_label(new QLabel(this)), activity_label(new QLabel(this)),
      tabs(new QTabWidget(this)), my_work_list(new QTreeWidget(this)),
      map_list(new QTreeWidget(this)),
      start_button(new QPushButton(tr("Start updating"), this)),
      open_project_button(new QPushButton(tr("Open selected map"), this)),
      new_button(new QPushButton(tr("New map…"), this)),
      refresh_button(new QPushButton(tr("Refresh"), this)) {
  setWindowTitle(tr("Map Studio — maps and my work"));
#if defined(MAPPER_MOBILE)
  if (window) {
    setAttribute(Qt::WA_WindowPropagation);
    resize(window->size());
  }
  auto mobile_font = font();
  mobile_font.setPointSizeF(16.0);
  setFont(mobile_font);
  first_use_page->setObjectName(QStringLiteral("mapHubFirstUse"));
  first_use_page->setStyleSheet(QStringLiteral(
      "QWidget#mapHubFirstUse { background: palette(window); }"
      "QFrame#mapHubChoiceGroup, QFrame#mapHubConnectionCard { "
      "background: transparent; border: 0; }"
      "QCommandLinkButton#mapHubChoice { background: transparent; border: 0; "
      "padding: 7px 2px; text-align: left; }"
      "QCommandLinkButton#mapHubChoice:pressed { background: "
      "palette(alternate-base); }"
      "QToolButton#mapHubBack { color: palette(link); border: 0; "
      "padding: 8px 2px; text-align: left; }"
      "QLineEdit { background: palette(base); border: 1px solid "
      "palette(midlight); border-radius: 10px; padding: 8px 10px; }"
      "QPushButton#mapHubPrimary { background: palette(button); color: "
      "palette(button-text); border: 2px solid palette(accent); border-radius: 12px; "
      "padding: 10px 14px; }"
      "QPushButton#mapHubQuiet { background: transparent; border: 0; "
      "color: palette(link); padding: 8px; text-align: left; }"
      "QWidget#mapHubFooter { background: palette(base); border-top: 1px "
      "solid palette(midlight); }"));
  library_page->setObjectName(QStringLiteral("mapHubLibrary"));
  library_page->setStyleSheet(QStringLiteral(
      "QWidget#mapHubLibrary { background: palette(window); }"
      "QTabWidget::pane { background: transparent; border: 0; }"
      "QTabBar::tab { background: transparent; padding: 9px 12px; "
      "border: 0; color: palette(window-text); }"
      "QTabBar::tab:selected { color: palette(window-text); border-bottom: 3px "
      "solid palette(accent); }"
      "QTreeWidget { background: palette(window); border: 0; }"
      "QTreeWidget#mapHubVenueList::item:selected { background: transparent; "
      "color: palette(text); }"
      "QToolButton#mapHubVenueMore { background: transparent; border: 0; "
      "border-radius: 10px; padding: 8px; }"
      "QToolButton#mapHubVenueMore:pressed { background: "
      "palette(alternate-base); }"
      "QPushButton#mapHubLibraryPrimary { background: palette(button); "
      "color: palette(button-text); border: 2px solid palette(accent); border-radius: 12px; "
      "padding: 10px 14px; }"
      "QPushButton#mapHubLibraryQuiet { background: palette(base); border: "
      "1px solid palette(midlight); border-radius: 10px; padding: 8px; }"));
#else
  resize(880, 640);
#endif
  pages->setMinimumSize({});
  pages->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Expanding);

  auto *first_use_title =
      new QLabel(tr("Connect to Map Studio"), first_use_page);
  auto title_font = first_use_title->font();
  title_font.setPointSizeF(title_font.pointSizeF() * 1.65);
  title_font.setBold(true);
  first_use_title->setFont(title_font);
  auto *first_use_intro = new QLabel(
      tr("Sign in securely with your Map Studio passkey, or connect with a "
         "token."),
      first_use_page);
  first_use_intro->setWordWrap(true);
  first_use_intro->setStyleSheet(
      QStringLiteral("color: palette(window-text);"));
  first_use_status->setWordWrap(true);

  first_use_server->setPlaceholderText(default_server_url);
  auto *workspace_row = new QWidget(first_use_page);
  auto *workspace_layout = new QHBoxLayout(workspace_row);
  workspace_layout->setContentsMargins({});
  workspace_layout->addWidget(first_use_workspace, 1);
  workspace_layout->addWidget(first_use_browse);
#if defined(MAPPER_MOBILE)
  first_use_account_tabs->hide();
  first_use_flow = new QStackedWidget(first_use_page);

  auto make_back_button = [this](QWidget *parent) {
    auto *back = new QToolButton(parent);
    back->setText(tr("‹ Map Studio"));
    back->setObjectName(QStringLiteral("mapHubBack"));
    back->setToolButtonStyle(Qt::ToolButtonTextOnly);
    back->setAutoRaise(true);
    connect(back, &QToolButton::clicked, this,
            [this] { first_use_flow->setCurrentIndex(0); });
    return back;
  };
  auto make_flow_title = [](const QString &text, QWidget *parent) {
    auto *label = new QLabel(text, parent);
    auto font = label->font();
    font.setPointSizeF(font.pointSizeF() * 1.55);
    font.setBold(true);
    label->setFont(font);
    return label;
  };

  auto *landing_page = new QWidget(first_use_flow);
  auto *landing_layout = new QVBoxLayout(landing_page);
  landing_layout->setContentsMargins(20, 18, 20, 18);
  landing_layout->setSpacing(12);
  landing_layout->addWidget(first_use_title);
  landing_layout->addWidget(first_use_intro);
  landing_layout->addSpacing(10);
  auto *passkey_choice = new QCommandLinkButton(
      tr("Sign in with passkey"),
      tr("Open Map Studio in the browser, sign in, and approve this device."),
      landing_page);
  passkey_choice->setObjectName(QStringLiteral("mapHubChoice"));
  auto choice_font = passkey_choice->font();
  choice_font.setPointSizeF(18.0);
  passkey_choice->setFont(choice_font);
  passkey_choice->setIcon(ActionIcon::fromName(u"arrow-right"));
  passkey_choice->setIconSize(QSize(24, 24));
  passkey_choice->setMinimumHeight(80);
  auto *token_choice = new QCommandLinkButton(
      tr("Connect an existing account"),
      tr("Paste a Mapper connection token from Map Studio."), landing_page);
  token_choice->setObjectName(QStringLiteral("mapHubChoice"));
  token_choice->setFont(choice_font);
  token_choice->setIcon(ActionIcon::fromName(u"arrow-right"));
  token_choice->setIconSize(QSize(24, 24));
  token_choice->setMinimumHeight(80);
  auto *choice_group = new QFrame(landing_page);
  choice_group->setObjectName(QStringLiteral("mapHubChoiceGroup"));
  auto *choice_layout = new QVBoxLayout(choice_group);
  choice_layout->setContentsMargins({});
  choice_layout->setSpacing(0);
  choice_layout->addWidget(passkey_choice);
  auto *choice_separator = new QFrame(choice_group);
  choice_separator->setFrameShape(QFrame::NoFrame);
  choice_separator->setFixedHeight(1);
  choice_separator->setStyleSheet(
      QStringLiteral("background: palette(midlight); border: 0;"));
  choice_layout->addWidget(choice_separator);
  choice_layout->addWidget(token_choice);
  landing_layout->addWidget(choice_group);
  landing_layout->addSpacing(6);

  auto *connection_card = new QFrame(landing_page);
  connection_card->setObjectName(QStringLiteral("mapHubConnectionCard"));
  auto *connection_card_layout = new QVBoxLayout(connection_card);
  connection_card_layout->setContentsMargins(2, 6, 2, 6);
  connection_card_layout->setSpacing(4);
  auto *connection_heading = new QLabel(tr("Connection"), landing_page);
  auto connection_heading_font = connection_heading->font();
  connection_heading_font.setBold(true);
  connection_heading->setFont(connection_heading_font);
  connection_card_layout->addWidget(connection_heading);
  first_use_connection_summary = new QLabel(landing_page);
  first_use_connection_summary->setWordWrap(true);
  first_use_connection_summary->setStyleSheet(
      QStringLiteral("color: palette(window-text);"));
  connection_card_layout->addWidget(first_use_connection_summary);
  auto *change_connection =
      new QPushButton(tr("Change server or workspace"), landing_page);
  change_connection->setObjectName(QStringLiteral("mapHubQuiet"));
  connection_card_layout->addWidget(change_connection);
  landing_layout->addWidget(connection_card);
  landing_layout->addStretch();
  first_use_flow->addWidget(landing_page);

  auto *token_page = new QWidget(first_use_flow);
  auto *token_layout = new QVBoxLayout(token_page);
  token_layout->setContentsMargins(20, 12, 20, 18);
  token_layout->setSpacing(12);
  token_layout->addWidget(make_back_button(token_page));
  token_layout->addWidget(make_flow_title(tr("Connect account"), token_page));
  auto *token_help = new QLabel(
      tr("Paste a Mapper connection token from Map Studio below. It is "
         "stored securely on this device."),
      token_page);
  token_help->setWordWrap(true);
  token_help->setStyleSheet(
      QStringLiteral("color: palette(window-text);"));
  token_layout->addWidget(token_help);
  token_layout->addWidget(new QLabel(tr("Connection token"), token_page));
  first_use_token->setEchoMode(QLineEdit::Password);
  first_use_token->setPlaceholderText(tr("Mapper API token"));
  first_use_token->setMinimumHeight(44);
  token_layout->addWidget(first_use_token);
  connect_button->setText(tr("Connect to Map Studio"));
  connect_button->setMinimumHeight(48);
  connect_button->setObjectName(QStringLiteral("mapHubPrimary"));
  token_layout->addWidget(connect_button);
  token_layout->addStretch();
  first_use_flow->addWidget(token_page);

  auto *connection_page = new QWidget(first_use_flow);
  auto *connection_layout = new QVBoxLayout(connection_page);
  connection_layout->setContentsMargins(20, 12, 20, 18);
  connection_layout->setSpacing(12);
  connection_layout->addWidget(make_back_button(connection_page));
  connection_layout->addWidget(
      make_flow_title(tr("Connection details"), connection_page));
  auto *connection_help = new QLabel(
      tr("Most people can keep these defaults. Change them only for another "
         "Map Studio server or workspace location."),
      connection_page);
  connection_help->setWordWrap(true);
  connection_help->setStyleSheet(
      QStringLiteral("color: palette(window-text);"));
  connection_layout->addWidget(connection_help);
  auto *connection_form = new QFormLayout;
  connection_form->setRowWrapPolicy(QFormLayout::WrapAllRows);
  connection_form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
  connection_form->addRow(tr("Map Studio server"), first_use_server);
  connection_form->addRow(tr("Local map workspaces"), workspace_row);
  connection_layout->addLayout(connection_form);
  auto *connection_done = new QPushButton(tr("Done"), connection_page);
  connection_done->setMinimumHeight(48);
  connection_done->setObjectName(QStringLiteral("mapHubPrimary"));
  connection_layout->addWidget(connection_done);
  connection_layout->addStretch();
  first_use_flow->addWidget(connection_page);

  passkey_page = new QWidget(first_use_flow);
  auto *passkey_layout = new QVBoxLayout(passkey_page);
  passkey_layout->setContentsMargins(20, 12, 20, 18);
  passkey_layout->setSpacing(12);
  auto *passkey_back = make_back_button(passkey_page);
  passkey_layout->addWidget(passkey_back);
  passkey_layout->addWidget(
      make_flow_title(tr("Sign in with passkey"), passkey_page));
  auto *passkey_help = new QLabel(
      tr("The browser will open Map Studio. Sign in with your passkey, confirm "
         "the matching code, then return to Mapper."),
      passkey_page);
  passkey_help->setWordWrap(true);
  passkey_help->setStyleSheet(
      QStringLiteral("color: palette(window-text);"));
  passkey_layout->addWidget(passkey_help);
  auto *code_heading = new QLabel(tr("Confirmation code"), passkey_page);
  passkey_layout->addWidget(code_heading);
  passkey_code = new QLabel(passkey_page);
  auto code_font = passkey_code->font();
  code_font.setPointSizeF(28.0);
  code_font.setBold(true);
  code_font.setLetterSpacing(QFont::AbsoluteSpacing, 3.0);
  passkey_code->setFont(code_font);
  passkey_layout->addWidget(passkey_code);
  passkey_status = new QLabel(passkey_page);
  passkey_status->setWordWrap(true);
  passkey_layout->addWidget(passkey_status);
  passkey_open_browser =
      new QPushButton(tr("Open Map Studio in Browser"), passkey_page);
  passkey_open_browser->setMinimumHeight(48);
  passkey_open_browser->setObjectName(QStringLiteral("mapHubPrimary"));
  passkey_open_browser->hide();
  passkey_layout->addWidget(passkey_open_browser);
  passkey_layout->addStretch();
  first_use_flow->addWidget(passkey_page);

  connect(passkey_choice, &QCommandLinkButton::clicked, this,
          &MapHubDialog::beginPasskeyConnection);
  connect(passkey_back, &QAbstractButton::clicked, this,
          &MapHubDialog::clearPasskeyConnection);
  connect(passkey_open_browser, &QAbstractButton::clicked, this, [this] {
    if (!passkey_verification_url.isEmpty())
      QDesktopServices::openUrl(passkey_verification_url);
  });
  connect(token_choice, &QCommandLinkButton::clicked, this,
          [this, token_page] {
            first_use_flow->setCurrentWidget(token_page);
            first_use_token->setFocus();
          });
  connect(change_connection, &QAbstractButton::clicked, this,
          [this, connection_page] {
            first_use_flow->setCurrentWidget(connection_page);
          });
  connect(connection_done, &QAbstractButton::clicked, this, [this] {
    first_use_connection_summary->setText(
        tr("%1\nMaps stay in %2")
            .arg(first_use_server->text(), first_use_workspace->text()));
    first_use_flow->setCurrentIndex(0);
  });
#else
  auto *connection_form = new QFormLayout;
  connection_form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
  connection_form->addRow(tr("Map Studio server:"), first_use_server);
  connection_form->addRow(tr("Local map workspaces:"), workspace_row);

  passkey_page = new QWidget(first_use_account_tabs);
  auto *passkey_layout = new QVBoxLayout(passkey_page);
  auto *passkey_help = new QLabel(
      tr("Sign in securely in your browser with a passkey. Confirm the "
         "matching code there, then return to Mapper."),
      passkey_page);
  passkey_help->setWordWrap(true);
  passkey_layout->addWidget(passkey_help);
  passkey_start = new QPushButton(tr("Sign in with passkey…"), passkey_page);
  passkey_layout->addWidget(passkey_start);
  auto *code_heading = new QLabel(tr("Confirmation code:"), passkey_page);
  passkey_layout->addWidget(code_heading);
  passkey_code = new QLabel(passkey_page);
  auto code_font = passkey_code->font();
  code_font.setPointSizeF(code_font.pointSizeF() * 1.8);
  code_font.setBold(true);
  code_font.setLetterSpacing(QFont::AbsoluteSpacing, 2.0);
  passkey_code->setFont(code_font);
  passkey_layout->addWidget(passkey_code);
  passkey_status = new QLabel(passkey_page);
  passkey_status->setWordWrap(true);
  passkey_layout->addWidget(passkey_status);
  passkey_open_browser =
      new QPushButton(tr("Open Map Studio in browser"), passkey_page);
  passkey_open_browser->hide();
  passkey_layout->addWidget(passkey_open_browser);
  passkey_layout->addStretch();
  first_use_account_tabs->addTab(passkey_page, tr("Passkey"));
  connect(passkey_start, &QAbstractButton::clicked, this,
          &MapHubDialog::beginPasskeyConnection);
  connect(passkey_open_browser, &QAbstractButton::clicked, this, [this] {
    if (!passkey_verification_url.isEmpty())
      QDesktopServices::openUrl(passkey_verification_url);
  });

  auto *token_page = new QWidget(first_use_account_tabs);
  auto *token_form = new QFormLayout(token_page);
  token_form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
  first_use_token->setEchoMode(QLineEdit::Password);
  first_use_token->setPlaceholderText(tr("Mapper API token"));
  auto *token_help = new QLabel(
      tr("Use this if a Map Studio administrator gave you an account token."),
      token_page);
  token_help->setWordWrap(true);
  token_form->addRow(token_help);
  token_form->addRow(tr("Account token:"), first_use_token);
  token_form->addRow(connect_button);
  first_use_account_tabs->addTab(token_page,
                                 tr("Paste Mapper connection token"));
#endif

  auto *first_use_close = new QPushButton(tr("Not now"), first_use_page);
#if defined(MAPPER_MOBILE)
  first_use_close->setMinimumHeight(44);
  first_use_close->setObjectName(QStringLiteral("mapHubQuiet"));
  auto *first_use_page_layout = new QVBoxLayout(first_use_page);
  first_use_page_layout->setContentsMargins({});
  first_use_page_layout->setSpacing(0);
  first_use_page_layout->addWidget(first_use_flow, 1);
  auto *mobile_footer = new QWidget(first_use_page);
  mobile_footer->setObjectName(QStringLiteral("mapHubFooter"));
  auto *mobile_footer_layout = new QVBoxLayout(mobile_footer);
  mobile_footer_layout->setContentsMargins(20, 8, 20, 14);
  mobile_footer_layout->addWidget(first_use_status);
  mobile_footer_layout->addWidget(first_use_close);
  first_use_page_layout->addWidget(mobile_footer);
#else
  auto *first_use_buttons = new QHBoxLayout;
  first_use_buttons->addStretch();
  first_use_buttons->addWidget(first_use_close);
  auto *first_use_content = new QWidget(first_use_page);
  auto *first_use_layout = new QVBoxLayout(first_use_content);
  first_use_layout->addStretch();
  first_use_layout->addWidget(first_use_title);
  first_use_layout->addWidget(first_use_intro);
  first_use_layout->addSpacing(8);
  first_use_layout->addLayout(connection_form);
  first_use_layout->addWidget(first_use_account_tabs);
  first_use_layout->addWidget(first_use_status);
  first_use_layout->addLayout(first_use_buttons);
  first_use_layout->addStretch();
  auto *first_use_scroll = new QScrollArea(first_use_page);
  first_use_scroll->setWidgetResizable(true);
  first_use_scroll->setFrameShape(QFrame::NoFrame);
  first_use_scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
  QScroller::grabGesture(first_use_scroll, QScroller::TouchGesture);
  first_use_scroll->setWidget(first_use_content);
  auto *first_use_page_layout = new QVBoxLayout(first_use_page);
  first_use_page_layout->setContentsMargins({});
  first_use_page_layout->addWidget(first_use_scroll);
#endif

  connection_label->setWordWrap(true);
  activity_label->setWordWrap(true);
  my_work_list->setHeaderLabels(
      {tr("Map"), tr("Venue"), tr("Revision"), tr("Updating since")});
  my_work_list->setRootIsDecorated(false);
  map_list->setHeaderLabels({tr("Venue / map"), tr("Revision"),
                             tr("Updating"), tr("Updated"), QString{}});
  map_list->setRootIsDecorated(true);
#if defined(MAPPER_MOBILE)
  tabs->addTab(my_work_list, tr("My work"));
  tabs->addTab(map_list, tr("Maps"));
  tabs->tabBar()->setExpanding(true);
  tabs->tabBar()->setUsesScrollButtons(false);
  for (auto *tree : {my_work_list, map_list}) {
    tree->setHeaderHidden(true);
    tree->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    tree->setWordWrap(true);
    tree->setUniformRowHeights(false);
    tree->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    tree->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    tree->setStyleSheet(QStringLiteral(
        "QTreeView::item { color: palette(window-text); padding: 10px 6px; }"));
    configureMobileLibraryTree(tree);
    for (int column = 1; column < tree->columnCount(); ++column)
      tree->setColumnHidden(column, true);
  }
  map_list->setRootIsDecorated(false);
  map_list->setObjectName(QStringLiteral("mapHubVenueList"));
  map_list->setSelectionMode(QAbstractItemView::NoSelection);
  map_list->setFocusPolicy(Qt::NoFocus);
  map_list->setEditTriggers(QAbstractItemView::NoEditTriggers);
  map_list->setColumnHidden(4, false);
  map_list->header()->setSectionResizeMode(4, QHeaderView::Fixed);
  map_list->setColumnWidth(4, 52);
#else
  map_list->setColumnHidden(4, true);
  tabs->addTab(map_list, tr("Maps"));
  tabs->addTab(my_work_list, tr("My work"));
#endif
  auto *buttons = new QVBoxLayout;
#if defined(MAPPER_MOBILE)
  start_button->setText(tr("Continue updating"));
  open_project_button->setText(tr("View selected revision"));
  new_button->setText(tr("Create new map"));
  for (auto *button : {start_button, open_project_button, new_button}) {
    button->setMinimumHeight(44);
    button->setObjectName(QStringLiteral("mapHubLibraryPrimary"));
  }
  buttons->setSpacing(8);
#endif
  buttons->addWidget(start_button);
  buttons->addWidget(open_project_button);
  buttons->addWidget(new_button);
#if defined(MAPPER_MOBILE)
  auto *close = new QPushButton(tr("Close"), this);
  refresh_button->setObjectName(QStringLiteral("mapHubLibraryQuiet"));
  close->setObjectName(QStringLiteral("mapHubLibraryQuiet"));
  auto *utility_buttons = new QHBoxLayout;
  utility_buttons->setSpacing(8);
  utility_buttons->addWidget(refresh_button);
  utility_buttons->addWidget(close);
  buttons->addLayout(utility_buttons);
#else
  buttons->addStretch();
  buttons->addWidget(refresh_button);
  auto *close = new QPushButton(tr("Close"), this);
  buttons->addWidget(close);
  buttons->setDirection(QBoxLayout::LeftToRight);
#endif
  auto *library_layout = new QVBoxLayout(library_page);
#if defined(MAPPER_MOBILE)
  library_layout->setContentsMargins(12, 12, 12, 12);
  auto *library_title = new QLabel(tr("Map Studio"), library_page);
  auto library_title_font = library_title->font();
  library_title_font.setPointSizeF(library_title_font.pointSizeF() * 1.6);
  library_title_font.setBold(true);
  library_title->setFont(library_title_font);
  library_layout->addWidget(library_title);
  connection_label->setStyleSheet(
      QStringLiteral("color: palette(window-text);"));
  activity_label->setStyleSheet(
      QStringLiteral("color: palette(window-text);"));
#endif
  library_layout->addWidget(connection_label);
  library_layout->addWidget(tabs, 1);
  library_layout->addWidget(activity_label);
  library_layout->addLayout(buttons);
  pages->addWidget(first_use_page);
  pages->addWidget(library_page);
  auto *layout = new QVBoxLayout(this);
  layout->addWidget(pages);
  connect(first_use_browse, &QPushButton::clicked, this,
          &MapHubDialog::browseFirstUseWorkspace);
  connect(connect_button, &QPushButton::clicked, this,
          &MapHubDialog::connectExistingAccount);
  connect(first_use_close, &QPushButton::clicked, this, &QDialog::reject);
  connect(refresh_button, &QPushButton::clicked, this, &MapHubDialog::refresh);
  connect(start_button, &QPushButton::clicked, this,
          &MapHubDialog::startSelectedMap);
  connect(open_project_button, &QPushButton::clicked, this,
          &MapHubDialog::openSelectedProject);
  connect(new_button, &QPushButton::clicked, this,
          &MapHubDialog::createConnectedMap);
  connect(close, &QPushButton::clicked, this, &QDialog::reject);
  connect(my_work_list, &QTreeWidget::itemSelectionChanged, this,
          &MapHubDialog::updateActions);
  connect(map_list, &QTreeWidget::itemSelectionChanged, this,
          &MapHubDialog::updateActions);
#if defined(MAPPER_MOBILE)
  connect(map_list, &QAbstractItemView::pressed, this, [this] {
    map_list->setCurrentItem(nullptr);
    map_list->clearSelection();
  });
#endif
  connect(tabs, &QTabWidget::currentChanged, this,
          &MapHubDialog::updateActions);
#if defined(MAPPER_MOBILE)
  connect(tabs, &QTabWidget::currentChanged, this, [this](int index) {
    if (auto *tree = qobject_cast<QTreeWidget *>(tabs->widget(index))) {
      QTimer::singleShot(0, tree, [tree] { refreshMobileLibraryTree(tree); });
    }
  });
#endif
  connect(my_work_list, &QTreeWidget::itemDoubleClicked, this,
          [this] { startSelectedMap(); });
  connect(map_list, &QTreeWidget::itemDoubleClicked, this,
          [this] { openSelectedProject(); });
#if defined(MAPPER_MOBILE)
  Util::keepStyleSheetsSynchronizedWithPalette(this);
#endif
  refresh();
}

MapHubDialog::~MapHubDialog() = default;

void MapHubDialog::showFirstUse(const QString &problem) {
  clearPasskeyConnection();
  auto server =
      Settings::getInstance().getSetting(Settings::MapHub_ServerUrl).toString();
  // Map Hub users still have its URL saved. Map Studio replaced it, so offer
  // the Map Studio server instead.
  if (server.trimmed().isEmpty() ||
      QUrl::fromUserInput(server).host().compare(
          retired_map_hub_host, Qt::CaseInsensitive) == 0)
    server = default_server_url;
  first_use_server->setText(server);
  auto workspace_root = Settings::getInstance()
                            .getSetting(Settings::MapHub_WorkspaceRoot)
                            .toString();
  workspace_root = normalizedMapHubWorkspaceRoot(workspace_root);
  Settings::getInstance().setSetting(Settings::MapHub_WorkspaceRoot,
                                     workspace_root);
  first_use_workspace->setText(workspace_root);
  if (first_use_connection_summary) {
    first_use_connection_summary->setText(
        tr("%1\nMaps stay in %2").arg(server, workspace_root));
  }
  if (first_use_flow)
    first_use_flow->setCurrentIndex(0);
#if !defined(MAPPER_MOBILE)
  first_use_account_tabs->setCurrentWidget(passkey_page);
#endif
  first_use_status->setText(problem);
  pages->setCurrentWidget(first_use_page);
#if !defined(MAPPER_MOBILE)
  passkey_start->setFocus();
#endif
}

void MapHubDialog::showLibrary() { pages->setCurrentWidget(library_page); }

void MapHubDialog::setFirstUseBusy(bool value, const QString &message) {
  first_use_status->setText(message);
  first_use_server->setEnabled(!value);
  first_use_workspace->setEnabled(!value);
  first_use_browse->setEnabled(!value);
  first_use_token->setEnabled(!value);
  first_use_account_tabs->setEnabled(!value);
  if (first_use_flow)
    first_use_flow->setEnabled(!value);
  connect_button->setEnabled(!value);
}

void MapHubDialog::browseFirstUseWorkspace() {
  auto selected = QFileDialog::getExistingDirectory(
      this, tr("Choose Map Studio workspace folder"),
      first_use_workspace->text());
  if (!selected.isEmpty())
    first_use_workspace->setText(selected);
}

void MapHubDialog::probeServer(const QString &server,
                               std::function<void()> on_map_studio) {
  auto *probe = new MapHubApiClient(server, QString{}, this);
  probe->health([this, probe, server,
                 on_map_studio = std::move(on_map_studio)](
                    const QJsonObject &response,
                    const MapHubApiClient::Error &error) {
    probe->deleteLater();
    if (!error &&
        response.value(QStringLiteral("api")).toString() == QLatin1String("v2")) {
      on_map_studio();
      return;
    }
    if (error && error.http_status == 0) {
      setFirstUseBusy(false, tr("Mapper could not reach %1: %2")
                                 .arg(server, error.message));
      return;
    }
    setFirstUseBusy(
        false,
        tr("%1 is not a Map Studio server. Map Hub has been replaced by "
           "Cascade Map Studio; connect to %2 instead.")
            .arg(server, default_server_url));
  });
}

void MapHubDialog::beginPasskeyConnection() {
  QString server;
  QString workspace_root;
  if (!firstUseConnection(server, workspace_root))
    return;

  clearPasskeyConnection();
  setFirstUseBusy(true, tr("Checking the Map Studio server…"));
  probeServer(server, [this, server, workspace_root] {
    setFirstUseBusy(true, tr("Creating a secure sign-in request…"));
    passkey_server = server;
    passkey_workspace_root = workspace_root;
#if defined(MAPPER_MOBILE)
    const auto client_name =
        tr("Mapper on %1").arg(QSysInfo::prettyProductName().section(QLatin1Char(' '), 0, 0));
#else
    const auto client_name = tr("Mapper desktop");
#endif
    passkey_connection =
        new MapHubDeviceAuthorization(server, client_name, this);
    connect(passkey_connection,
            &MapHubDeviceAuthorization::verificationRequired, this,
            [this](const QUrl &url, const QString &user_code) {
              passkey_verification_url = url;
              passkey_code->setText(user_code);
              passkey_status->setText(tr("Waiting for approval in browser…"));
              passkey_open_browser->show();
#if defined(MAPPER_MOBILE)
              passkey_open_browser->setText(tr("Open Map Studio in Browser"));
#else
              passkey_open_browser->setText(tr("Open Map Studio in browser"));
#endif
              setFirstUseBusy(false);
#if defined(MAPPER_MOBILE)
              first_use_flow->setCurrentWidget(passkey_page);
#else
              first_use_account_tabs->setCurrentWidget(passkey_page);
#endif
              if (!QDesktopServices::openUrl(passkey_verification_url))
                passkey_status->setText(
                    tr("Mapper could not open the browser. Use the button "
                       "below to try again."));
            });
    connect(passkey_connection, &MapHubDeviceAuthorization::completed, this,
            [this](const MapHubDeviceAuthorization::Result &result,
                   const MapHubApiClient::Error &error) {
              auto *connection = passkey_connection.data();
              passkey_connection = nullptr;
              if (connection)
                connection->deleteLater();
              if (error) {
                setFirstUseBusy(false, error.message);
                if (passkey_status)
                  passkey_status->setText(error.message);
                return;
              }
              const auto connected_server = passkey_server;
              const auto connected_workspace_root = passkey_workspace_root;
              clearPasskeyConnection();
              verifyAndSaveConnection(connected_server,
                                      connected_workspace_root, result.token);
            });
    passkey_connection->start();
  });
}

void MapHubDialog::clearPasskeyConnection() {
  if (passkey_connection) {
    auto *connection = passkey_connection.data();
    passkey_connection = nullptr;
    disconnect(connection, nullptr, this, nullptr);
    connection->cancel();
    connection->deleteLater();
  }
  passkey_server.clear();
  passkey_workspace_root.clear();
  passkey_verification_url.clear();
  if (passkey_code)
    passkey_code->clear();
  if (passkey_status)
    passkey_status->clear();
  if (passkey_open_browser)
    passkey_open_browser->hide();
}

bool MapHubDialog::firstUseConnection(QString &server,
                                      QString &workspace_root) {
  auto url = QUrl::fromUserInput(first_use_server->text().trimmed());
  if (!MapHubApiClient::isAcceptableServerUrl(url)) {
    QMessageBox::warning(this, tr("Map Studio"),
                         tr("Enter an HTTPS Map Studio URL. HTTP is allowed "
                            "only for localhost development."));
    return false;
  }
  server = url.adjusted(QUrl::StripTrailingSlash).toString();
  workspace_root = first_use_workspace->text().trimmed();
  workspace_root = normalizedMapHubWorkspaceRoot(workspace_root);
  if (DocumentPath::isContentUri(workspace_root)) {
    QMessageBox::warning(
        this, tr("Map Studio"),
        tr("Choose a local folder for Map Studio workspaces. Individual maps "
           "can still be exported through the document provider."));
    return false;
  }
  workspace_root = QDir(workspace_root).absolutePath();
  auto const problem = prepareMapHubWorkspaceRoot(workspace_root);
  if (!problem.isEmpty()) {
    QMessageBox::warning(this, tr("Map Studio"), problem);
    return false;
  }
  return true;
}

bool MapHubDialog::saveFirstUseConnection(const QString &server,
                                          const QString &workspace_root,
                                          const QString &token,
                                          QString &error) {
  auto stored = MapHubCredentials::writeToken(server, token);
  if (!stored) {
    error = stored.error;
    return false;
  }
  auto old_server =
      Settings::getInstance().getSetting(Settings::MapHub_ServerUrl).toString();
  if (old_server != server)
    imagery::TileNetworkManager::instance().clearBearerCredential(
        QUrl(old_server));
  Settings::getInstance().setSetting(Settings::MapHub_ServerUrl, server);
  Settings::getInstance().setSetting(Settings::MapHub_WorkspaceRoot,
                                     workspace_root);
  imagery::TileNetworkManager::instance().setBearerCredential(
      QUrl(server), token.toUtf8(),
      MapHubCredentials::accountName(server).toUtf8());
  return true;
}

void MapHubDialog::verifyAndSaveConnection(const QString &server,
                                           const QString &workspace_root,
                                           const QString &token) {
  setFirstUseBusy(true, tr("Checking the account…"));
  auto *request_client = new MapHubApiClient(server, token, this);
  request_client->me([this, request_client, server, workspace_root, token](
                         const QJsonObject &response,
                         const MapHubApiClient::Error &error) {
    request_client->deleteLater();
    if (error) {
      setFirstUseBusy(false,
                      error.code == QLatin1String("unauthorized")
                          ? tr("Map Studio did not accept this account token.")
                          : error.message);
      return;
    }
    const auto user_id = response.value(QStringLiteral("user"))
                             .toObject()
                             .value(QStringLiteral("id"))
                             .toString();
    if (QUuid(user_id).isNull()) {
      setFirstUseBusy(false,
                      tr("Map Studio did not identify the account. Nothing "
                         "was saved."));
      return;
    }
    QString storage_error;
    if (!saveFirstUseConnection(server, workspace_root, token, storage_error)) {
      setFirstUseBusy(false, storage_error);
      return;
    }
    first_use_token->clear();
    setFirstUseBusy(false);
    refresh();
  });
}

void MapHubDialog::connectExistingAccount() {
  QString server;
  QString workspace_root;
  if (!firstUseConnection(server, workspace_root))
    return;
  auto token = first_use_token->text().trimmed();
  if (token.isEmpty()) {
    QMessageBox::warning(this, tr("Map Studio"),
                         tr("Enter the account token you were given."));
    return;
  }
  setFirstUseBusy(true, tr("Checking the Map Studio server…"));
  probeServer(server, [this, server, workspace_root, token] {
    verifyAndSaveConnection(server, workspace_root, token);
  });
}

QString MapHubDialog::myUserId() const {
  return me_response.value(QStringLiteral("user"))
      .toObject()
      .value(QStringLiteral("id"))
      .toString();
}

bool MapHubDialog::canEdit() const {
  return me_response.value(QStringLiteral("capabilities"))
      .toObject()
      .value(QStringLiteral("can_edit"))
      .toBool();
}

bool MapHubDialog::canCreateMap() const {
  return me_response.value(QStringLiteral("capabilities"))
      .toObject()
      .value(QStringLiteral("can_create_map"))
      .toBool();
}

QString MapHubDialog::mapperRoleMessage() const {
  return tr("Your Map Studio account can view maps but not update them. A "
            "club admin must grant you the mapper role.");
}

QJsonObject MapHubDialog::mapById(const QString &map_id) const {
  for (const auto value : maps_response) {
    const auto map = value.toObject();
    if (map.value(QStringLiteral("id")).toString() == map_id)
      return map;
  }
  return {};
}

void MapHubDialog::setBusy(bool value, const QString &message) {
  busy = value;
  activity_label->setText(message);
  refresh_button->setEnabled(!busy);
  updateActions();
}

void MapHubDialog::showError(const QString &title,
                             const MapHubApiClient::Error &error) {
  auto detail = error.message;
  if (error.code == QLatin1String("unauthorized"))
    detail = tr("This device's Map Studio connection has expired. Reconnect "
                "from Map Studio, then try again. Your local maps are "
                "unchanged.");
  else if (error.code == QLatin1String("forbidden"))
    detail = mapperRoleMessage();
  else if (error.code == QLatin1String("not_found"))
    detail = tr("This map is no longer on Map Studio. Refresh the list and "
                "try again.");
  else if (error.code == QLatin1String("network_error") &&
           error.http_status == 0)
    detail = tr("Mapper could not reach Map Studio. Your work remains saved "
                "on this device; try again when the connection is "
                "available.");
  else if (error.code == QLatin1String("timeout"))
    detail = tr("Map Studio did not answer in time. Your work remains saved "
                "on this device; try again in a moment.");
  if (detail.isEmpty())
    detail = tr("Map Studio could not complete that request. Nothing local "
                "was discarded or overwritten.");
  QMessageBox box(QMessageBox::Warning, title, detail, QMessageBox::Ok, this);
  if (!error.code.isEmpty())
    box.setDetailedText(tr("Map Studio diagnostic code: %1").arg(error.code));
  box.exec();
}

void MapHubDialog::refresh() {
  if (client) {
    client->deleteLater();
    client = nullptr;
  }
  auto server =
      Settings::getInstance().getSetting(Settings::MapHub_ServerUrl).toString();
  auto credential = MapHubCredentials::readToken(server);
  if (!credential.error.isEmpty()) {
    showFirstUse(tr("Mapper could not read the saved Map Studio account: %1")
                     .arg(credential.error));
    setFirstUseBusy(false, first_use_status->text());
    return;
  }
  if (credential.token.isEmpty()) {
    showFirstUse();
    setFirstUseBusy(false);
    return;
  }
  if (QUrl::fromUserInput(server).host().compare(
          retired_map_hub_host, Qt::CaseInsensitive) == 0) {
    showFirstUse(tr("Map Hub has been replaced by Cascade Map Studio. "
                    "Connect to Map Studio to continue; your local maps are "
                    "unchanged."));
    setFirstUseBusy(false, first_use_status->text());
    return;
  }
  client = new MapHubApiClient(server, credential.token, this);
  if (!client->isConfigured()) {
    showFirstUse(client->configurationError());
    setFirstUseBusy(false, first_use_status->text());
    return;
  }
  showLibrary();
  imagery::TileNetworkManager::instance().setBearerCredential(
      QUrl(server), credential.token.toUtf8(),
      MapHubCredentials::accountName(server).toUtf8());
  setBusy(true, tr("Loading maps…"));
  auto *request_client = client.data();
  request_client->me([this, server, request_client](
                         const QJsonObject &me,
                         const MapHubApiClient::Error &error) {
    if (client != request_client)
      return;
    if (error) {
      setBusy(false);
      if (error.code == QLatin1String("unauthorized")) {
        showFirstUse(tr("This device's Map Studio connection has expired. "
                        "Connect again; your local maps are unchanged."));
        setFirstUseBusy(false, first_use_status->text());
        return;
      }
      if (error.http_status == 404 ||
          error.code == QLatin1String("invalid_response")) {
        // The saved server answers, but not as Map Studio: most likely the
        // retired Map Hub.
        showFirstUse(tr("%1 is not a Map Studio server. Map Hub has been "
                        "replaced by Cascade Map Studio; connect to Map "
                        "Studio to continue.")
                         .arg(server));
        setFirstUseBusy(false, first_use_status->text());
        return;
      }
      connection_label->setText(
          tr("Could not connect to %1: %2").arg(server, error.message));
      return;
    }
    request_client->maps([this, server, request_client, me](
                             const QJsonObject &response,
                             const MapHubApiClient::Error &maps_error) {
      if (client != request_client)
        return;
      if (maps_error) {
        connection_label->setText(tr("Could not load the maps on %1: %2")
                                      .arg(server, maps_error.message));
        setBusy(false);
        return;
      }
      populate(me, response.value(QStringLiteral("maps")).toArray());
      setBusy(false);
    });
  });
}

void MapHubDialog::populate(const QJsonObject &me, const QJsonArray &maps) {
#if defined(MAPPER_MOBILE)
  for (auto *tree : {my_work_list, map_list})
    tree->setUpdatesEnabled(false);
#endif
  me_response = me;
  maps_response = maps;
  const auto user = me.value(QStringLiteral("user")).toObject();
  const auto my_id = user.value(QStringLiteral("id")).toString();
  const auto my_name = user.value(QStringLiteral("display_name")).toString();
  const auto server =
      Settings::getInstance().getSetting(Settings::MapHub_ServerUrl).toString();
  if (!my_id.isEmpty()) {
    // Field sketches attribute their strokes to this account.
    const auto account_key =
        QStringLiteral("FieldSketches/MapHub/%1/")
            .arg(QString::fromLatin1(
                QCryptographicHash::hash(server.toUtf8(),
                                         QCryptographicHash::Sha256)
                    .toHex()));
    QSettings settings;
    settings.setValue(account_key + QStringLiteral("person_id"), my_id);
    settings.setValue(account_key + QStringLiteral("display_name"), my_name);
  }
  auto connection_text = tr("Connected to %1 as %2")
                             .arg(QUrl::fromUserInput(server).host(), my_name);
  if (!canEdit())
    connection_text += QLatin1Char('\n') +
                       tr("You can view and open maps. A club admin can grant "
                          "you the mapper role to update them.");
  connection_label->setText(connection_text);

  const auto claim_state = [&my_id](const QJsonObject &map) {
    const auto claim = map.value(QStringLiteral("claim")).toObject();
    if (claim.isEmpty())
      return QString{};
    return claim.value(QStringLiteral("user_id")).toString() == my_id
               ? QStringLiteral("mine")
               : QStringLiteral("other");
  };
  const auto claim_text = [&claim_state](const QJsonObject &map) {
    const auto state = claim_state(map);
    if (state.isEmpty())
      return QString{};
    if (state == QLatin1String("mine"))
      return tr("updating (you)");
    auto name = map.value(QStringLiteral("claim"))
                    .toObject()
                    .value(QStringLiteral("display_name"))
                    .toString();
    if (name.isEmpty())
      name = tr("another mapper");
    return tr("being updated by %1").arg(name);
  };
  const auto revision_text = [](const QJsonObject &map) {
    const auto revision =
        map.value(QStringLiteral("current_revision")).toObject();
    return revision.isEmpty()
               ? tr("no revision yet")
               : tr("r%1").arg(
                     revision.value(QStringLiteral("number")).toInt());
  };
  const auto has_revision = [](const QJsonObject &map) {
    return !map.value(QStringLiteral("current_revision")).toObject().isEmpty();
  };
  const auto map_title = [](const QJsonObject &map) {
    auto title = map.value(QStringLiteral("title")).toString();
    return title.isEmpty() ? tr("Untitled map") : title;
  };

  QVector<QJsonObject> sorted;
  for (const auto value : maps)
    sorted.append(value.toObject());
  std::sort(sorted.begin(), sorted.end(),
            [](const QJsonObject &a, const QJsonObject &b) {
              const auto by_group = mapGroup(a).localeAwareCompare(mapGroup(b));
              if (by_group != 0)
                return by_group < 0;
              return a.value(QStringLiteral("title"))
                         .toString()
                         .localeAwareCompare(
                             b.value(QStringLiteral("title")).toString()) < 0;
            });

  my_work_list->clear();
  for (const auto &map : sorted) {
    if (claim_state(map) != QLatin1String("mine"))
      continue;
    const auto since = formatTimestamp(map.value(QStringLiteral("claim"))
                                           .toObject()
                                           .value(QStringLiteral("claimed_at"))
                                           .toString());
    auto *item = new QTreeWidgetItem(
        my_work_list,
        {map_title(map), mapGroup(map), revision_text(map), since});
    item->setData(0, id_role, map.value(QStringLiteral("id")).toString());
    item->setData(0, item_kind_role, QStringLiteral("map"));
    item->setData(0, title_role, map_title(map));
    item->setData(0, has_revision_role, has_revision(map));
    item->setData(0, claim_state_role, QStringLiteral("mine"));
#if defined(MAPPER_MOBILE)
    QStringList details{mapGroup(map), revision_text(map)};
    if (!since.isEmpty())
      details.append(tr("since %1").arg(since));
    details.removeAll(QString{});
    item->setText(0, map_title(map) + QLatin1Char('\n') +
                         details.join(QStringLiteral("  •  ")));
#endif
  }
  if (my_work_list->topLevelItemCount() == 0) {
    auto *placeholder = new QTreeWidgetItem(
        my_work_list, {tr("You are not updating any maps. Choose a map in "
                          "Maps and start updating it."),
                       {}, {}, {}});
    placeholder->setData(0, item_kind_role, QStringLiteral("placeholder"));
    placeholder->setFlags((placeholder->flags() | Qt::ItemIsEnabled) &
                          ~Qt::ItemIsSelectable);
  }
#if !defined(MAPPER_MOBILE)
  for (int column = 0; column < my_work_list->columnCount(); ++column)
    my_work_list->resizeColumnToContents(column);
#endif

  map_list->clear();
  QStringList groups;
  QHash<QString, QVector<QJsonObject>> maps_by_group;
  for (const auto &map : sorted) {
    const auto group = mapGroup(map);
    if (!maps_by_group.contains(group))
      groups.append(group);
    maps_by_group[group].append(map);
  }
  // Maps without a venue or region come last.
  if (groups.removeAll(QString{}) > 0)
    groups.append(QString{});
#if defined(MAPPER_MOBILE)
  for (const auto &group : std::as_const(groups)) {
    const auto group_maps = maps_by_group.value(group);
    const auto name = group.isEmpty() ? tr("No venue") : group;
    auto *item = new QTreeWidgetItem({name, {}, {}, {}, {}});
    item->setData(0, item_kind_role, QStringLiteral("venue"));
    item->setData(0, title_role, name);
    item->setText(0, name + QLatin1Char('\n') +
                         tr("%n map(s)", nullptr, int(group_maps.size())));
    item->setFlags(item->flags() & ~Qt::ItemIsSelectable);
    map_list->addTopLevelItem(item);

    auto *more = new QToolButton(map_list);
    more->setObjectName(QStringLiteral("mapHubVenueMore"));
    more->setAutoRaise(true);
    more->setFocusPolicy(Qt::NoFocus);
    more->setIcon(ActionIcon::fromName(u"three-dots"));
    more->setIconSize(QSize(24, 24));
    more->setMinimumSize(44, 44);
    more->setToolTip(tr("Maps at %1").arg(name));
    more->setAccessibleName(tr("Choose a map at %1").arg(name));
    more->setPopupMode(QToolButton::InstantPopup);
    auto *menu = new QMenu(more);
    for (const auto &map : group_maps) {
      const auto map_id = map.value(QStringLiteral("id")).toString();
      const auto title = map_title(map);
      auto *map_menu = menu->addMenu(title);
      QStringList status{revision_text(map), claim_text(map)};
      status.removeAll(QString{});
      auto *status_action =
          map_menu->addAction(status.join(QStringLiteral("  •  ")));
      status_action->setEnabled(false);
      map_menu->addSeparator();
      auto *open_action = map_menu->addAction(tr("Open read-only"));
      open_action->setEnabled(has_revision(map));
      auto *update_action = map_menu->addAction(
          claim_state(map) == QLatin1String("mine") ? tr("Continue updating…")
                                                    : tr("Start updating…"));
      connect(open_action, &QAction::triggered, this,
              [this, map_id, title] { openProject(map_id, title); });
      connect(update_action, &QAction::triggered, this,
              [this, map_id, title] { startUpdatingFromLibrary(map_id, title); });
    }
    more->setMenu(menu);
    map_list->setItemWidget(item, 4, more);
  }
  map_list->header()->resizeSection(4, 52);
#else
  for (const auto &group : std::as_const(groups)) {
    const auto group_maps = maps_by_group.value(group);
    const auto name = group.isEmpty() ? tr("No venue") : group;
    auto *group_item = new QTreeWidgetItem({name, {}, {}, {}, {}});
    group_item->setData(0, item_kind_role, QStringLiteral("venue"));
    group_item->setData(0, title_role, name);
    group_item->setToolTip(0, tr("%n map(s)", nullptr, int(group_maps.size())));
    group_item->setFlags((group_item->flags() | Qt::ItemIsEnabled) &
                         ~Qt::ItemIsSelectable);
    auto group_font = group_item->font(0);
    group_font.setBold(true);
    group_item->setFont(0, group_font);
    map_list->addTopLevelItem(group_item);
    for (const auto &map : group_maps) {
      auto *item = new QTreeWidgetItem(
          group_item,
          {map_title(map), revision_text(map), claim_text(map),
           formatTimestamp(map.value(QStringLiteral("updated_at")).toString()),
           {}});
      item->setData(0, id_role, map.value(QStringLiteral("id")).toString());
      item->setData(0, item_kind_role, QStringLiteral("map"));
      item->setData(0, title_role, map_title(map));
      item->setData(0, has_revision_role, has_revision(map));
      item->setData(0, claim_state_role, claim_state(map));
    }
    group_item->setExpanded(true);
  }
  for (int column = 0; column < 4; ++column)
    map_list->resizeColumnToContents(column);
#endif

  // A read-only map's "Start updating" link opens this dialog: select it.
  QString document_error;
  const auto current_document =
      window && !window->currentPath().isEmpty()
          ? MapHubReadOnlyDocument::loadForMap(window->currentPath(),
                                               &document_error)
          : MapHubReadOnlyDocument{};
  if (current_document.isValid()) {
    QTreeWidgetItemIterator candidate(map_list);
    while (*candidate) {
      if ((*candidate)->data(0, item_kind_role).toString() ==
              QLatin1String("map") &&
          (*candidate)->data(0, id_role).toString() ==
              current_document.project_id) {
        map_list->setCurrentItem(*candidate);
        if ((*candidate)->parent())
          (*candidate)->parent()->setExpanded(true);
        tabs->setCurrentWidget(map_list);
        break;
      }
      ++candidate;
    }
  }
  updateActions();
#if defined(MAPPER_MOBILE)
  for (auto *tree : {my_work_list, map_list})
    tree->setUpdatesEnabled(true);
  QTimer::singleShot(0, this, [this] {
    for (auto *tree : {my_work_list, map_list})
      refreshMobileLibraryTree(tree);
  });
#endif
}

void MapHubDialog::updateActions() {
  const auto *current_tab = tabs->currentWidget();
  const auto showing_maps = current_tab == map_list;
  const auto showing_my_work = current_tab == my_work_list;
  auto *item = showing_maps ? map_list->currentItem()
               : showing_my_work ? my_work_list->currentItem()
                                 : nullptr;
  const auto map_selected =
      item && item->data(0, item_kind_role).toString() == QLatin1String("map");
  const auto state =
      map_selected ? item->data(0, claim_state_role).toString() : QString{};
#if defined(MAPPER_MOBILE)
  start_button->setVisible(showing_my_work);
  open_project_button->setVisible(false);
#else
  start_button->setVisible(showing_maps || showing_my_work);
  open_project_button->setVisible(showing_maps);
#endif
  start_button->setText(state == QLatin1String("mine")
                            ? tr("Continue updating")
                            : tr("Start updating"));
  start_button->setEnabled(!busy && map_selected && canEdit() &&
                           state != QLatin1String("other"));
  start_button->setToolTip(
      !canEdit() ? mapperRoleMessage()
      : state == QLatin1String("other")
          ? tr("Another mapper is updating this map.")
          : tr("Claim this map for updating. Other mappers can still open "
               "it read-only."));
  open_project_button->setText(tr("Open selected map read-only"));
  open_project_button->setEnabled(
      !busy && showing_maps && map_selected &&
      item->data(0, has_revision_role).toBool());
  new_button->setVisible(showing_maps);
  new_button->setEnabled(!busy && canCreateMap());
}

QString MapHubDialog::uniqueDestination(const QString &map_title,
                                        const QString &map_id,
                                        int revision_number,
                                        const QString &extension) const {
  auto root = Settings::getInstance()
                  .getSetting(Settings::MapHub_WorkspaceRoot)
                  .toString();
  root = normalizedMapHubWorkspaceRoot(root);
  auto directory = QDir(root).filePath(safeFileName(map_title) +
                                       QStringLiteral("--") +
                                       shortStableId(map_id));
  QDir().mkpath(directory);
  auto base = safeFileName(map_title) +
              (revision_number > 0 ? QStringLiteral("-r%1").arg(revision_number)
                                   : QString{}) +
              QLatin1Char('.') + extension;
  auto path = QDir(directory).filePath(base);
  if (!QFileInfo::exists(path))
    return path;
  return QDir(directory).filePath(
      safeFileName(map_title) +
      QStringLiteral("-r%1-%2-%3.%4")
          .arg(revision_number)
          .arg(QDateTime::currentDateTimeUtc().toString(
              QStringLiteral("yyyyMMdd-HHmmss")))
          .arg(QUuid::createUuid().toString(QUuid::WithoutBraces).left(8),
               extension));
}

void MapHubDialog::openSelectedProject() {
  auto *item = map_list->currentItem();
  if (!item || busy ||
      item->data(0, item_kind_role).toString() != QLatin1String("map"))
    return;
  const auto map_id = item->data(0, id_role).toString();
  auto title = item->data(0, title_role).toString();
  if (title.isEmpty())
    title = item->text(0);
  openProject(map_id, title);
}

void MapHubDialog::openProject(const QString &map_id, const QString &title) {
  if (busy || !client || map_id.isEmpty())
    return;
  const auto map = mapById(map_id);
  const auto revision =
      map.value(QStringLiteral("current_revision")).toObject();
  if (revision.isEmpty()) {
    QMessageBox::information(
        this, tr("No revision yet"),
        tr("“%1” has no published revision yet, so there is nothing to open "
           "read-only.")
            .arg(title));
    return;
  }
  const auto revision_id = revision.value(QStringLiteral("id")).toString();
  const auto revision_number = revision.value(QStringLiteral("number")).toInt();
  const auto revision_sha =
      revision.value(QStringLiteral("sha256")).toString().toLower();
  const auto revision_size =
      revision.value(QStringLiteral("size_bytes")).toInteger(-1);
  const auto download_url =
      QUrl(revision.value(QStringLiteral("download_url")).toString());
  if (QUuid(revision_id).isNull() || revision_number < 1 ||
      !validSha256(revision_sha) || revision_size < 1 ||
      !download_url.isValid() || download_url.isEmpty()) {
    QMessageBox::warning(
        this, tr("Invalid map response"),
        tr("Map Studio did not return a complete, verifiable revision. "
           "Nothing was opened."));
    return;
  }

  const auto server =
      Settings::getInstance().getSetting(Settings::MapHub_ServerUrl).toString();
  const auto destination =
      readOnlyDestination(server, title, map_id, revision_id, revision_number,
                          QStringLiteral("omap"));
  if (destination.isEmpty()) {
    QMessageBox::warning(
        this, tr("Could not prepare map"),
        tr("Mapper could not create its private Map Studio library cache."));
    return;
  }

  MapHubReadOnlyDocument document;
  document.local_map_path = destination;
  document.server_url = server;
  document.project_id = map_id;
  document.project_title = map.value(QStringLiteral("title")).toString();
  if (document.project_title.isEmpty())
    document.project_title = title;
  document.revision_id = revision_id;
  document.revision_number = revision_number;
  document.revision_sha256 = revision_sha;
  document.revision_size_bytes = revision_size;
  document.artifact_kind = QStringLiteral("omap");
  document.artifact_name = QFileInfo(destination).fileName();
  document.manifest_url = templatesManifestUrl(server, map_id);
  document.last_checked_at = QDateTime::currentDateTimeUtc();
  if (!document.isValid()) {
    QMessageBox::warning(
        this, tr("Invalid map response"),
        tr("Map Studio did not identify the map and revision consistently. "
           "Nothing was opened."));
    return;
  }

  auto open_verified = [this, document](const QString &path) {
#ifdef MAPPER_MOBILE
    if (window->hasOpenedFile() &&
        DocumentPath::canonical(window->currentPath()) !=
            DocumentPath::canonical(path) &&
        !window->closeFile()) {
      setBusy(false);
      return;
    }
#endif
    setBusy(false);
    if (window->openMapHubReadOnly(path, document))
      accept();
  };

  setBusy(true, tr("Loading the templates of %1…").arg(title));
  auto *request_client = client.data();
  request_client->mapDetails(
      map_id, [this, request_client, document, destination, download_url,
               revision_sha, revision_size,
               open_verified = std::move(open_verified)](
                  const QJsonObject &details,
                  const MapHubApiClient::Error &details_error) mutable {
        if (client != request_client)
          return;
        if (!details_error) {
          const auto manifest = MapHubImageryCatalog::manifestFromMapStudio(
              details.value(QStringLiteral("map")).toObject(),
              details.value(QStringLiteral("templates")).toArray());
          auto installed =
              MapHubImageryCatalog::install(manifest, document.manifest_url);
          if (!installed)
            QMessageBox::warning(this, tr("Map opened without its templates"),
                                 installed.error);
        }

        const QFileInfo cached(destination);
        QString cached_hash_error;
        const auto cached_hash =
            cached.isFile() && cached.size() == revision_size
                ? MapHubApiClient::sha256ForFile(destination,
                                                 &cached_hash_error)
                : QString{};
        if (cached_hash.compare(revision_sha, Qt::CaseInsensitive) == 0) {
          open_verified(destination);
          return;
        }

        if (cached.exists())
          QFile::setPermissions(destination, QFileDevice::ReadOwner |
                                                 QFileDevice::WriteOwner);
        setBusy(true, tr("Downloading and verifying read-only revision r%1…")
                          .arg(document.revision_number));
        request_client->downloadArtifact(
            download_url, revision_sha, revision_size, destination,
            [this, request_client, open_verified = std::move(open_verified)](
                const QString &path,
                const MapHubApiClient::Error &download_error) mutable {
              if (client != request_client)
                return;
              if (download_error) {
                setBusy(false);
                showError(tr("Could not download map"), download_error);
                return;
              }
              open_verified(path);
            });
      });
}

void MapHubDialog::startSelectedMap() {
  auto *tree = tabs->currentWidget() == map_list ? map_list : my_work_list;
  auto *item = tree->currentItem();
  if (!item || busy ||
      item->data(0, item_kind_role).toString() != QLatin1String("map"))
    return;
  const auto map_id = item->data(0, id_role).toString();
  auto title = item->data(0, title_role).toString();
  if (title.isEmpty())
    title = item->text(0);
  startUpdatingFromLibrary(map_id, title);
}

void MapHubDialog::startUpdatingFromLibrary(const QString &map_id,
                                            const QString &map_title) {
  if (busy)
    return;
  if (!canEdit()) {
    QMessageBox::information(this, tr("Mapper role required"),
                             mapperRoleMessage());
    return;
  }
  const auto map = mapById(map_id);
  const auto claim = map.value(QStringLiteral("claim")).toObject();
  if (!claim.isEmpty() &&
      claim.value(QStringLiteral("user_id")).toString() != myUserId()) {
    explainClaimed(map_id);
    return;
  }
  startUpdating(map_id, map_title, ManagedMapWorkspace{}, map);
}

void MapHubDialog::explainClaimed(const QString &map_id) {
  if (!client)
    return;
  setBusy(true, tr("Checking who is updating this map…"));
  auto *request_client = client.data();
  request_client->mapDetails(map_id, [this, request_client, map_id](
                                         const QJsonObject &details,
                                         const MapHubApiClient::Error &error) {
    if (client != request_client)
      return;
    setBusy(false);
    auto claim = details.value(QStringLiteral("map"))
                     .toObject()
                     .value(QStringLiteral("claim"))
                     .toObject();
    if (error || claim.isEmpty())
      claim = mapById(map_id).value(QStringLiteral("claim")).toObject();
    const auto name = claim.value(QStringLiteral("display_name")).toString();
    const auto since =
        formatTimestamp(claim.value(QStringLiteral("claimed_at")).toString());
    const auto who =
        name.isEmpty() ? tr("Another mapper is updating this map.")
        : since.isEmpty()
            ? tr("%1 is updating this map.").arg(name)
            : tr("%1 is updating this map (since %2).").arg(name, since);
    QMessageBox::information(
        this, tr("Map is being updated"),
        who + QLatin1Char('\n') +
            tr("You can still open its current revision read-only."));
    refresh();
  });
}

void MapHubDialog::startUpdating(const QString &map_id,
                                 const QString &map_title,
                                 const ManagedMapWorkspace &defaults,
                                 const QJsonObject &known_map) {
  if (busy || !client || QUuid(map_id).isNull())
    return;
  setBusy(true, tr("Claiming %1 for updating…").arg(map_title));
  auto *request_client = client.data();
  request_client->claimMap(map_id, [this, request_client, map_id, map_title,
                                    defaults, known_map](
                                       const QJsonObject &claim_response,
                                       const MapHubApiClient::Error &error) {
    if (client != request_client)
      return;
    if (error) {
      setBusy(false);
      if (error.code == QLatin1String("map_claimed")) {
        explainClaimed(map_id);
        return;
      }
      if (error.code == QLatin1String("forbidden")) {
        QMessageBox::information(this, tr("Mapper role required"),
                                 mapperRoleMessage());
        return;
      }
      showError(tr("Could not start updating %1").arg(map_title), error);
      return;
    }
    const auto claim = claim_response.value(QStringLiteral("claim")).toObject();
    if (claim.isEmpty() ||
        (!myUserId().isEmpty() &&
         claim.value(QStringLiteral("user_id")).toString() != myUserId())) {
      setBusy(false);
      QMessageBox::warning(this, tr("Invalid claim response"),
                           tr("Map Studio did not confirm your claim on this "
                              "map. Nothing was downloaded."));
      return;
    }

    setBusy(true, tr("Loading %1…").arg(map_title));
    request_client->mapDetails(
        map_id, [this, request_client, map_id, map_title, defaults, known_map,
                 claim_response](const QJsonObject &details,
                                 const MapHubApiClient::Error &details_error) {
          if (client != request_client)
            return;
          auto map = details.value(QStringLiteral("map")).toObject();
          auto revisions = details.value(QStringLiteral("revisions")).toArray();
          if (details_error ||
              map.value(QStringLiteral("id")).toString() != map_id) {
            map = known_map.isEmpty() ? mapById(map_id) : known_map;
            revisions = {};
            // Without a working file, the cached current revision would
            // become the base, and it may be stale. Only a new map (no
            // revision) can go ahead; its imagery is loaded when it opens.
            const auto has_working_file =
                !claim_response.value(QStringLiteral("working_file"))
                     .toObject()
                     .isEmpty();
            if (!has_working_file &&
                !map.value(QStringLiteral("current_revision"))
                     .toObject()
                     .isEmpty()) {
              setBusy(false);
              QMessageBox::warning(
                  this, tr("Could not load map"),
                  tr("You are now updating “%1”, but Mapper could not load "
                     "its current revision: %2\nChoose it in My work to try "
                     "again.")
                      .arg(map_title, details_error.message));
              refresh();
              return;
            }
          } else {
            const auto server = Settings::getInstance()
                                    .getSetting(Settings::MapHub_ServerUrl)
                                    .toString();
            const auto manifest = MapHubImageryCatalog::manifestFromMapStudio(
                map, details.value(QStringLiteral("templates")).toArray());
            auto installed = MapHubImageryCatalog::install(
                manifest, templatesManifestUrl(server, map_id));
            if (!installed)
              QMessageBox::warning(this, tr("Map opened without its templates"),
                                   installed.error);
          }
          if (map.value(QStringLiteral("id")).toString() != map_id) {
            setBusy(false);
            QMessageBox::warning(
                this, tr("Could not load map"),
                tr("You are now updating “%1”, but Mapper could not load the "
                   "map. Refresh and choose it in My work.")
                    .arg(map_title));
            return;
          }
          if (map.value(QStringLiteral("title")).toString().isEmpty())
            map.insert(QStringLiteral("title"), map_title);
          beginWorkingCopy(map, claim_response, revisions, defaults);
        });
  });
}

void MapHubDialog::beginWorkingCopy(const QJsonObject &map,
                                    const QJsonObject &claim_response,
                                    const QJsonArray &revisions,
                                    const ManagedMapWorkspace &defaults) {
  const auto server =
      Settings::getInstance().getSetting(Settings::MapHub_ServerUrl).toString();
  const auto map_id = map.value(QStringLiteral("id")).toString();
  const auto map_title = map.value(QStringLiteral("title")).toString();
  const auto working_file =
      claim_response.value(QStringLiteral("working_file")).toObject();
  const auto current_revision =
      map.value(QStringLiteral("current_revision")).toObject();
  const bool resume = !working_file.isEmpty();

  const auto file_id = working_file.value(QStringLiteral("id")).toString();
  const auto file_sha =
      working_file.value(QStringLiteral("sha256")).toString().toLower();
  const auto file_size =
      working_file.value(QStringLiteral("size_bytes")).toInteger(-1);
  const auto file_url =
      QUrl(working_file.value(QStringLiteral("download_url")).toString());
  const auto file_map_id =
      working_file.value(QStringLiteral("map_id")).toString();
  if (resume &&
      (QUuid(file_id).isNull() || !validSha256(file_sha) || file_size < 1 ||
       !file_url.isValid() || file_url.isEmpty() ||
       (!file_map_id.isEmpty() && file_map_id != map_id))) {
    setBusy(false);
    QMessageBox::warning(
        this, tr("Invalid working file"),
        tr("Map Studio returned an incomplete record of your unpublished "
           "work. Nothing was downloaded or changed locally."));
    return;
  }

  // The revision this work started from: the working file's base when
  // resuming, otherwise the current revision.
  QJsonObject base;
  if (resume) {
    const auto base_id =
        working_file.value(QStringLiteral("base_revision_id")).toString();
    if (!base_id.isEmpty()) {
      if (current_revision.value(QStringLiteral("id")).toString() == base_id)
        base = current_revision;
      for (const auto value : revisions) {
        if (!base.isEmpty())
          break;
        const auto revision = value.toObject();
        if (revision.value(QStringLiteral("id")).toString() == base_id)
          base = revision;
      }
      if (base.isEmpty())
        base = {{QStringLiteral("id"), base_id}};
    }
  } else {
    base = current_revision;
    if (!base.isEmpty()) {
      const auto url =
          QUrl(base.value(QStringLiteral("download_url")).toString());
      if (QUuid(base.value(QStringLiteral("id")).toString()).isNull() ||
          base.value(QStringLiteral("number")).toInt() < 1 ||
          !validSha256(base.value(QStringLiteral("sha256")).toString().toLower()) ||
          base.value(QStringLiteral("size_bytes")).toInteger(-1) < 1 ||
          !url.isValid() || url.isEmpty()) {
        setBusy(false);
        QMessageBox::warning(
            this, tr("Incomplete map revision"),
            tr("Map Studio did not provide a complete downloadable revision. "
               "Nothing was created locally."));
        return;
      }
    }
  }

  auto managed = defaults;
  managed.server_url = server;
  managed.project_id = map_id;
  managed.workspace_id = map_id;
  managed.project_title = map_title;
  const auto epsg = map.value(QStringLiteral("canonical_epsg")).toInt();
  if (epsg > 0)
    managed.target_crs = QStringLiteral("EPSG:%1").arg(epsg);
  const auto scale = map.value(QStringLiteral("scale")).toInt();
  if (scale > 0)
    managed.target_scale = scale;
  managed.base_revision_id = base.value(QStringLiteral("id")).toString();
  managed.base_revision_number = base.value(QStringLiteral("number")).toInt();
  managed.base_sha256 =
      base.value(QStringLiteral("sha256")).toString().toLower();
  managed.active_revision_id = managed.base_revision_id;
  managed.active_revision_number = managed.base_revision_number;
  managed.active_sha256 = managed.base_sha256;
  managed.base_artifact_kind = QStringLiteral("omap");
  if (resume) {
    managed.file_version_id = file_id;
    managed.file_sha256 = file_sha;
    managed.file_generation =
        working_file.value(QStringLiteral("generation")).toInteger();
    managed.file_size_bytes = file_size;
    managed.file_download_url = file_url.toString();
  }
  managed.file_protocol = ManagedMapWorkspace::map_studio_file_protocol;
  managed.status = QStringLiteral("claimed");
  managed.manifest_url = templatesManifestUrl(server, map_id);

  // Reopen this device's copy when it still holds exactly the work to resume.
  QString existing_error;
  const auto existing =
      ManagedMapWorkspace::findForWorkspace(server, map_id, &existing_error);
  if (existing.isValid() &&
      existing.file_protocol == ManagedMapWorkspace::map_studio_file_protocol &&
      QFileInfo::exists(existing.local_map_path)) {
    const auto expected_sha = resume ? file_sha : managed.base_sha256;
    QString local_hash_error;
    const auto matches =
        expected_sha.isEmpty()
            // A new map that has not been uploaded yet.
            ? base.isEmpty()
            : MapHubApiClient::sha256ForFile(existing.local_map_path,
                                             &local_hash_error)
                      .compare(expected_sha, Qt::CaseInsensitive) == 0;
    auto reopen_existing = [&] {
      managed.local_map_path = existing.local_map_path;
      managed.source_artifact_path = existing.source_artifact_path;
      managed.client_instance_id = existing.client_instance_id;
      managed.base_artifact_name = existing.base_artifact_name;
      setBusy(false);
      if (window->openConnectedWorkspace(existing.local_map_path,
                                         existing.local_map_path, managed))
        accept();
    };
    if (matches) {
      reopen_existing();
      return;
    }
    // This device's copy differs from Map Studio. If it holds edits that
    // never reached Map Studio, never leave them behind silently.
    const auto local_sha =
        MapHubApiClient::sha256ForFile(existing.local_map_path,
                                       &local_hash_error)
            .toLower();
    const auto last_exchanged = existing.file_version_id.isEmpty()
                                    ? existing.base_sha256
                                    : existing.file_sha256;
    const bool local_unsent = !local_sha.isEmpty() &&
                              !last_exchanged.isEmpty() &&
                              local_sha != last_exchanged.toLower();
    if (local_unsent) {
      const bool server_unchanged =
          resume ? existing.file_version_id == file_id
                 : existing.file_version_id.isEmpty() &&
                       existing.base_revision_id == managed.base_revision_id;
      if (server_unchanged) {
        // Only this device moved on: continue with it; sync uploads it.
        reopen_existing();
        return;
      }
      auto other = working_file.value(QStringLiteral("device_name")).toString();
      if (other.isEmpty())
        other = tr("another device");
      QMessageBox box(
          QMessageBox::Question, tr("Two versions of %1").arg(map_title),
          resume ? tr("This device has edits to “%1” that never reached Map "
                      "Studio, and newer edits were saved from %2 since.\n\n"
                      "Which version do you want to continue with? The other "
                      "one stays on this device as a separate file:\n%3")
                       .arg(map_title, other,
                            QDir::toNativeSeparators(existing.local_map_path))
                 : tr("This device has edits to “%1” that never reached Map "
                      "Studio, and the map changed on Map Studio since.\n\n"
                      "Which version do you want to continue with? The other "
                      "one stays on this device as a separate file:\n%2")
                       .arg(map_title,
                            QDir::toNativeSeparators(existing.local_map_path)),
          QMessageBox::Cancel, this);
      auto *keep_local =
          box.addButton(tr("This Device's Edits"), QMessageBox::AcceptRole);
      auto *take_newer =
          box.addButton(tr("Newer Version"), QMessageBox::AcceptRole);
      box.setDefaultButton(take_newer);
      box.exec();
      if (box.clickedButton() == keep_local) {
        // Sync replaces the Map Studio version with this file.
        reopen_existing();
        return;
      }
      if (box.clickedButton() != take_newer) {
        setBusy(false);
        return;
      }
      // The local file becomes a standalone map; the newer one downloads.
      QString remove_error;
      ManagedMapWorkspace::removeForMap(existing.local_map_path, &remove_error);
    }
  }

  if (!resume && base.isEmpty()) {
    // A new map: no revision and no working file yet. The sync controller
    // uploads the first working file once the local map is saved.
    setBusy(false);
    window->createConnectedMap(managed);
    accept();
    return;
  }

  const auto download_url =
      resume ? file_url
             : QUrl(base.value(QStringLiteral("download_url")).toString());
  const auto download_sha =
      resume ? file_sha
             : base.value(QStringLiteral("sha256")).toString().toLower();
  const auto download_size =
      resume ? file_size : base.value(QStringLiteral("size_bytes")).toInteger();
  const auto destination = uniqueDestination(
      map_title, map_id, managed.base_revision_number, QStringLiteral("omap"));
  managed.local_map_path = destination;
  managed.base_artifact_name = QFileInfo(destination).fileName();
  setBusy(true, resume ? tr("Downloading your unpublished work on %1…")
                             .arg(map_title)
                       : tr("Downloading and verifying revision r%1 of %2…")
                             .arg(managed.base_revision_number)
                             .arg(map_title));
  auto *request_client = client.data();
  request_client->downloadArtifact(
      download_url, download_sha, download_size, destination,
      [this, request_client, managed](const QString &path,
                                      const MapHubApiClient::Error &error) {
        if (client != request_client)
          return;
        if (error) {
          setBusy(false);
          showError(tr("Could not download map"), error);
          return;
        }
#ifdef MAPPER_MOBILE
        if (window->hasOpenedFile() &&
            DocumentPath::canonical(window->currentPath()) !=
                DocumentPath::canonical(path) &&
            !window->closeFile()) {
          QFile::remove(path);
          setBusy(false);
          return;
        }
#endif
        setBusy(false);
        if (window->openConnectedWorkspace(path, path, managed))
          accept();
      });
}

void MapHubDialog::createConnectedMap() {
  if (busy || !client)
    return;
  ConnectedMapDialog dialog(maps_response, this);
  if (dialog.exec() != QDialog::Accepted)
    return;
  const auto payload = dialog.payload();
  const auto title = dialog.mapTitle();
  const auto workspace_defaults = dialog.workspaceDefaults();
  // The same request reuses its Idempotency-Key, so a retry after a lost
  // response returns the map created the first time.
  const auto payload_digest = QString::fromLatin1(
      QCryptographicHash::hash(
          QJsonDocument(payload).toJson(QJsonDocument::Compact),
          QCryptographicHash::Sha256)
          .toHex());
  QSettings transaction_state;
  transaction_state.beginGroup(QStringLiteral("MapHub/PendingProjectCreate"));
  auto idempotency_key =
      transaction_state.value(QStringLiteral("payload_digest")).toString() ==
              payload_digest
          ? transaction_state.value(QStringLiteral("idempotency_key"))
                .toString()
          : QString{};
  if (QUuid(idempotency_key).isNull())
    idempotency_key = QUuid::createUuid().toString(QUuid::WithoutBraces);
  transaction_state.setValue(QStringLiteral("payload_digest"), payload_digest);
  transaction_state.setValue(QStringLiteral("idempotency_key"),
                             idempotency_key);
  transaction_state.endGroup();
  setBusy(true, tr("Creating %1 on Map Studio…").arg(title));
  auto *request_client = client.data();
  request_client->createMap(
      payload, idempotency_key,
      [this, request_client, title, workspace_defaults](
          const QJsonObject &response, const MapHubApiClient::Error &error) {
        if (client != request_client)
          return;
        if (error) {
          setBusy(false);
          showError(tr("Could not create map"), error);
          return;
        }
        QSettings transaction_state;
        transaction_state.remove(QStringLiteral("MapHub/PendingProjectCreate"));
        const auto map = response.value(QStringLiteral("map")).toObject();
        const auto map_id = map.value(QStringLiteral("id")).toString();
        if (QUuid(map_id).isNull()) {
          setBusy(false);
          QMessageBox::warning(
              this, tr("Map created, but local work could not start"),
              tr("The map is safe on Map Studio, but the server did not "
                 "return its ID. Refresh the list before opening it."));
          refresh();
          return;
        }
        setBusy(false);
        startUpdating(map_id, title, workspace_defaults, map);
      });
}

} // namespace OpenOrienteering
