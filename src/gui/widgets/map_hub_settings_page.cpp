/*
 *    Copyright 2026 Ethan O'Connor
 *
 *    This file is part of OpenOrienteering.
 */

#include "map_hub_settings_page.h"

#include <QDesktopServices>
#include <QDir>
#include <QFileDialog>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QRegularExpression>
#include <QSysInfo>
#include <QToolButton>

#include "collaboration/map_hub_api_client.h"
#include "collaboration/map_hub_credentials.h"
#include "collaboration/map_hub_device_authorization.h"
#include "collaboration/map_hub_workspace.h"
#include "core/document_path.h"
#include "gui/util_gui.h"
#include "imagery/tile_network_manager.h"
#include "settings.h"

namespace OpenOrienteering {

MapHubSettingsPage::MapHubSettingsPage(QWidget *parent)
    : SettingsPage(parent), server_edit(new QLineEdit(this)),
      workspace_root_edit(new QLineEdit(this)), token_edit(new QLineEdit(this)),
      credential_status(new QLabel(this)),
      passkey_button(new QPushButton(tr("Connect with passkey…"), this)),
      test_button(new QPushButton(tr("Test connection"), this)),
      clear_button(new QPushButton(tr("Disconnect"), this)),
      invite_edit(new QLineEdit(this)),
      invitation_button(
          new QPushButton(tr("Set up account in browser…"), this)) {
  auto *layout = new QFormLayout(this);
  layout->addRow(Util::Headline::create(tr("Map Studio server")));
  server_edit->setPlaceholderText(QStringLiteral("https://maps.example.org"));
  layout->addRow(tr("Server URL:"), server_edit);

  auto *workspace_widget = new QWidget(this);
  auto *workspace_layout = new QHBoxLayout(workspace_widget);
  workspace_layout->setContentsMargins({});
  workspace_layout->addWidget(workspace_root_edit);
  auto *browse = new QToolButton(workspace_widget);
  browse->setText(QStringLiteral("…"));
  workspace_layout->addWidget(browse);
  layout->addRow(tr("Local workspaces:"), workspace_widget);

  layout->addRow(Util::Headline::create(tr("Connected account")));
  auto *passkey_help = new QLabel(
      tr("Connect through your browser with a passkey. Mapper stores the "
         "resulting account credential in this device's credential store and "
         "uses it for Map Studio maps and imagery."),
      this);
  passkey_help->setWordWrap(true);
  layout->addRow(passkey_help);
  layout->addRow(passkey_button);
  token_edit->setEchoMode(QLineEdit::Password);
  token_edit->setPlaceholderText(
      tr("Advanced: paste a Mapper API token to replace the stored token"));
  layout->addRow(tr("Advanced token:"), token_edit);
  credential_status->setWordWrap(true);
  layout->addRow(credential_status);
  auto *account_buttons = new QWidget(this);
  auto *account_layout = new QHBoxLayout(account_buttons);
  account_layout->setContentsMargins({});
  account_layout->addWidget(test_button);
  account_layout->addWidget(clear_button);
  account_layout->addStretch();
  layout->addRow(account_buttons);

  layout->addRow(Util::Headline::create(tr("Use an emailed invitation")));
  invite_edit->setEchoMode(QLineEdit::Password);
  auto *invitation_help = new QLabel(
      tr("Use this to create an account from an invitation. After setup, "
         "return here and choose Connect with passkey."),
      this);
  invitation_help->setWordWrap(true);
  layout->addRow(invitation_help);
  layout->addRow(tr("Invitation token:"), invite_edit);
  layout->addRow(invitation_button);

  connect(browse, &QToolButton::clicked, this, [this] {
    auto selected = QFileDialog::getExistingDirectory(
        this, tr("Choose Map Studio workspace folder"),
        workspace_root_edit->text());
    if (!selected.isEmpty())
      workspace_root_edit->setText(selected);
  });
  connect(test_button, &QPushButton::clicked, this,
          &MapHubSettingsPage::testConnection);
  connect(passkey_button, &QPushButton::clicked, this,
          &MapHubSettingsPage::connectWithPasskey);
  connect(clear_button, &QPushButton::clicked, this,
          &MapHubSettingsPage::clearCredential);
  connect(invitation_button, &QPushButton::clicked, this,
          &MapHubSettingsPage::openInvitation);
  reset();
}

QString MapHubSettingsPage::title() const { return tr("Map Studio"); }

QString MapHubSettingsPage::effectiveToken() const {
  if (!token_edit->text().trimmed().isEmpty())
    return token_edit->text().trimmed();
  return MapHubCredentials::readToken(server_edit->text().trimmed()).token;
}

void MapHubSettingsPage::updateCredentialStatus() {
  auto result = MapHubCredentials::readToken(server_edit->text().trimmed());
  if (!result.error.isEmpty())
    credential_status->setText(tr("Credential error: %1").arg(result.error));
  else if (result.token.isEmpty())
    credential_status->setText(
        tr("Not connected. Connect with a passkey to use Map Studio."));
  else if (result.used_fallback)
    credential_status->setText(
        tr("Connected. The account token is stored in an owner-only Mapper "
           "application file."));
  else
    credential_status->setText(tr("Connected. The account token is stored in "
                                  "the operating system credential store."));
  clear_button->setEnabled(!result.token.isEmpty());
}

void MapHubSettingsPage::apply() {
  auto server = server_edit->text().trimmed();
  auto url = QUrl::fromUserInput(server);
  if (!MapHubApiClient::isAcceptableServerUrl(url)) {
    emit applyFailed();
    QMessageBox::warning(this, tr("Map Studio"),
                         tr("Enter an HTTPS Map Studio URL. HTTP is allowed only "
                            "for localhost development."));
    return;
  }
  auto workspace_root =
      normalizedMapHubWorkspaceRoot(workspace_root_edit->text());
  if (DocumentPath::isContentUri(workspace_root)) {
    emit applyFailed();
    QMessageBox::warning(
        this, tr("Map Studio"),
        tr("Map Studio needs a local workspace directory so it can preserve "
           "original baselines beside normalized .omap files. Choose a local "
           "folder; individual maps can still be saved or exported through "
           "the document provider."));
    return;
  }
  workspace_root = QDir(workspace_root).absolutePath();
  if (auto const problem = prepareMapHubWorkspaceRoot(workspace_root);
      !problem.isEmpty()) {
    emit applyFailed();
    QMessageBox::warning(this, tr("Map Studio"), problem);
    return;
  }
  if (!token_edit->text().trimmed().isEmpty()) {
    auto result =
        MapHubCredentials::writeToken(server, token_edit->text().trimmed());
    if (!result) {
      emit applyFailed();
      QMessageBox::warning(this, tr("Map Studio"), result.error);
      return;
    }
    token_edit->clear();
  }
  if (loaded_server != server)
    imagery::TileNetworkManager::instance().clearBearerCredential(
        QUrl(loaded_server));
  auto stored = MapHubCredentials::readToken(server);
  if (!stored.token.isEmpty())
    imagery::TileNetworkManager::instance().setBearerCredential(
        QUrl(server), stored.token.toUtf8(),
        MapHubCredentials::accountName(server).toUtf8());
  setSetting(Settings::MapHub_ServerUrl, server);
  setSetting(Settings::MapHub_WorkspaceRoot, workspace_root);
  loaded_server = server;
  updateCredentialStatus();
}

void MapHubSettingsPage::reset() {
  loaded_server = getSetting(Settings::MapHub_ServerUrl).toString();
  server_edit->setText(loaded_server);
  auto root = normalizedMapHubWorkspaceRoot(
      getSetting(Settings::MapHub_WorkspaceRoot).toString());
  setSetting(Settings::MapHub_WorkspaceRoot, root);
  workspace_root_edit->setText(root);
  token_edit->clear();
  invite_edit->clear();
  updateCredentialStatus();
}

void MapHubSettingsPage::setBusy(bool busy) {
  passkey_button->setEnabled(!busy);
  test_button->setEnabled(!busy);
  invitation_button->setEnabled(!busy);
  server_edit->setEnabled(!busy);
}

void MapHubSettingsPage::connectWithPasskey() {
  const auto server = server_edit->text().trimmed();
  if (!MapHubApiClient::isAcceptableServerUrl(QUrl::fromUserInput(server))) {
    QMessageBox::warning(this, tr("Map Studio"),
                         tr("Enter an HTTPS Map Studio URL. HTTP is allowed only "
                            "for localhost development."));
    return;
  }
  if (passkey_connection)
    return;

  setBusy(true);
  credential_status->setText(tr("Preparing secure browser sign-in…"));
  const auto client_name = tr("Mapper on %1").arg(QSysInfo::machineHostName());
  passkey_connection =
      new MapHubDeviceAuthorization(server, client_name, this);
  connect(passkey_connection, &MapHubDeviceAuthorization::verificationRequired,
          this, [this](const QUrl &url, const QString &code) {
            credential_status->setText(
                code.isEmpty()
                    ? tr("Finish the passkey sign-in in your browser…")
                    : tr("Finish the passkey sign-in in your browser. "
                         "Confirm code %1.")
                          .arg(code));
            if (!QDesktopServices::openUrl(url)) {
              QMessageBox::warning(this, tr("Map Studio"),
                                   tr("Mapper could not open Map Studio in your "
                                      "browser."));
              passkey_connection->cancel();
            }
          });
  connect(
      passkey_connection, &MapHubDeviceAuthorization::completed, this,
      [this, server](const MapHubDeviceAuthorization::Result &result,
                     const MapHubApiClient::Error &error) {
        auto *connection = passkey_connection.data();
        passkey_connection = nullptr;
        if (connection)
          connection->deleteLater();
        setBusy(false);
        if (error) {
          credential_status->setText(error.message);
          return;
        }
        const auto stored = MapHubCredentials::writeToken(server, result.token);
        if (!stored) {
          credential_status->setText(stored.error);
          return;
        }
        if (loaded_server != server)
          imagery::TileNetworkManager::instance().clearBearerCredential(
              QUrl(loaded_server));
        imagery::TileNetworkManager::instance().setBearerCredential(
            QUrl(server), result.token.toUtf8(),
            MapHubCredentials::accountName(server).toUtf8());
        setSetting(Settings::MapHub_ServerUrl, server);
        loaded_server = server;
        credential_status->setText(
            result.organization_name.isEmpty()
                ? tr("Connected to Map Studio.")
                : tr("Connected to %1.").arg(result.organization_name));
        clear_button->setEnabled(true);
      });
  passkey_connection->start();
}

void MapHubSettingsPage::testConnection() {
  MapHubApiClient client(server_edit->text().trimmed(), effectiveToken(), this);
  if (!client.isConfigured()) {
    QMessageBox::warning(this, tr("Map Studio"), client.configurationError());
    return;
  }
  setBusy(true);
  auto *request_client = new MapHubApiClient(server_edit->text().trimmed(),
                                             effectiveToken(), this);
  request_client->me(
      [this, request_client](const QJsonObject &response,
                             const MapHubApiClient::Error &error) {
        setBusy(false);
        request_client->deleteLater();
        if (error)
          QMessageBox::warning(this, tr("Map Studio connection failed"),
                               error.message);
        else
          QMessageBox::information(
              this, tr("Map Studio"),
              tr("Connected as %1.")
                  .arg(response.value(QStringLiteral("user"))
                           .toObject()
                           .value(QStringLiteral("display_name"))
                           .toString()));
      });
}

void MapHubSettingsPage::clearCredential() {
  imagery::TileNetworkManager::instance().clearBearerCredential(
      QUrl(server_edit->text().trimmed()));
  auto result = MapHubCredentials::removeToken(server_edit->text().trimmed());
  if (!result)
    QMessageBox::warning(this, tr("Map Studio"), result.error);
  token_edit->clear();
  updateCredentialStatus();
}

void MapHubSettingsPage::openInvitation() {
  const auto server = server_edit->text().trimmed();
  const auto server_url = QUrl::fromUserInput(server);
  if (!MapHubApiClient::isAcceptableServerUrl(server_url)) {
    QMessageBox::warning(this, tr("Map Studio"),
                         tr("Enter an HTTPS Map Studio URL. HTTP is allowed only "
                            "for localhost development."));
    return;
  }
  const auto invitation = invite_edit->text().trimmed();
  static const QRegularExpression invitation_pattern(
      QStringLiteral("^[A-Za-z0-9_-]{20,200}$"));
  if (!invitation_pattern.match(invitation).hasMatch()) {
    QMessageBox::warning(this, tr("Map Studio"),
                         tr("Enter the invitation token from your map "
                            "librarian."));
    return;
  }
  auto url = server_url.adjusted(QUrl::StripTrailingSlash);
  url.setPath(QStringLiteral("/join/%1/").arg(invitation));
  url.setQuery(QString{});
  url.setFragment(QString{});
  if (!QDesktopServices::openUrl(url))
    QMessageBox::warning(this, tr("Map Studio"),
                         tr("Mapper could not open account setup in your "
                            "browser."));
}

} // namespace OpenOrienteering
