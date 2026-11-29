/*
 *    Copyright 2026 Ethan O'Connor
 *
 *    This file is part of OpenOrienteering.
 */

#ifndef OPENORIENTEERING_MAP_HUB_DIALOG_H
#define OPENORIENTEERING_MAP_HUB_DIALOG_H

#include <functional>

#include <QDialog>
#include <QJsonArray>
#include <QJsonObject>
#include <QPointer>

#include "collaboration/map_hub_api_client.h"

class QLabel;
class QLineEdit;
class QPushButton;
class QStackedWidget;
class QTabWidget;
class QTreeWidget;
class QTreeWidgetItem;
class QWidget;

namespace OpenOrienteering {

class MainWindow;
class MapHubDeviceAuthorization;
struct ManagedMapWorkspace;

/**
 * The Cascade Map Studio library: connect an account, browse the club's maps,
 * open a revision read-only, claim a map for updating, or create a new map.
 */
class MapHubDialog final : public QDialog {
  Q_OBJECT
public:
  explicit MapHubDialog(MainWindow *window);
  ~MapHubDialog() override;

private slots:
  void refresh();
  void startSelectedMap();
  void openSelectedProject();
  void createConnectedMap();
  void updateActions();
  void browseFirstUseWorkspace();
  void beginPasskeyConnection();
  void connectExistingAccount();

private:
  void showFirstUse(const QString &problem = {});
  void showLibrary();
  void setFirstUseBusy(bool busy, const QString &message = {});
  bool firstUseConnection(QString &server, QString &workspace_root);
  bool saveFirstUseConnection(const QString &server,
                              const QString &workspace_root,
                              const QString &token, QString &error);
  /** Calls on_map_studio only if server answers /api/v2/health as v2. */
  void probeServer(const QString &server, std::function<void()> on_map_studio);
  /** Checks token with me(), stores it and opens the library. */
  void verifyAndSaveConnection(const QString &server,
                               const QString &workspace_root,
                               const QString &token);
  void clearPasskeyConnection();
  void showError(const QString &title, const MapHubApiClient::Error &error);
  void populate(const QJsonObject &me, const QJsonArray &maps);
  QJsonObject mapById(const QString &map_id) const;
  QString myUserId() const;
  bool canEdit() const;
  bool canCreateMap() const;
  QString mapperRoleMessage() const;
  /** Checks role and claim locally, then calls startUpdating(). */
  void startUpdatingFromLibrary(const QString &map_id,
                                const QString &map_title);
  /** Claims the map, then opens or creates its local working copy.
   * known_map stands in for the map when its details cannot be loaded. */
  void startUpdating(const QString &map_id, const QString &map_title,
                     const ManagedMapWorkspace &defaults,
                     const QJsonObject &known_map);
  /** Tells the user who holds the claim on map_id. */
  void explainClaimed(const QString &map_id);
  void beginWorkingCopy(const QJsonObject &map, const QJsonObject &claim_response,
                        const QJsonArray &revisions,
                        const ManagedMapWorkspace &defaults);
  void openProject(const QString &map_id, const QString &map_title);
  QString uniqueDestination(const QString &map_title, const QString &map_id,
                            int revision_number,
                            const QString &extension) const;
  void setBusy(bool busy, const QString &message = {});

  MainWindow *window;
  QPointer<MapHubApiClient> client;
  QStackedWidget *pages;
  QWidget *first_use_page;
  QWidget *library_page;
  QLabel *first_use_status;
  QLineEdit *first_use_server;
  QLineEdit *first_use_workspace;
  QLineEdit *first_use_token;
  QTabWidget *first_use_account_tabs;
  QStackedWidget *first_use_flow = nullptr;
  QWidget *passkey_page = nullptr;
  QLabel *passkey_code = nullptr;
  QLabel *passkey_status = nullptr;
  QPushButton *passkey_start = nullptr;
  QPushButton *passkey_open_browser = nullptr;
  QPointer<MapHubDeviceAuthorization> passkey_connection;
  QLabel *first_use_connection_summary = nullptr;
  QPushButton *first_use_browse;
  QPushButton *connect_button;
  QLabel *connection_label;
  QLabel *activity_label;
  QTabWidget *tabs;
  QTreeWidget *my_work_list;
  QTreeWidget *map_list;
  QPushButton *start_button;
  QPushButton *open_project_button;
  QPushButton *new_button;
  QPushButton *refresh_button;
  QJsonObject me_response;
  QJsonArray maps_response;
  QString passkey_server;
  QString passkey_workspace_root;
  QUrl passkey_verification_url;
  bool busy = false;
};

} // namespace OpenOrienteering

#endif
