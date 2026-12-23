/*  This file is part of the KDE project
    SPDX-FileCopyrightText: 2021 Aleix Pol Gonzalez <aleixpol@kde.org>
    SPDX-FileCopyrightText: 2023 Devin Lin <devin@kde.org>

    SPDX-License-Identifier: GPL-2.0-or-later
*/
#include "QuickAuthDialog.h"
#include "IdentitiesModel.h"
#include "config.h"

#include <PolkitQt1/Authority>

#include <KConfigGroup>
#include <KLocalizedQmlContext>
#include <KLocalizedString>
#include <KNotification>
#include <KRuntimePlatform>
#include <KUser>

#include <QDebug>
#include <QFile>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickWindow>
#include <QRegularExpression>
#include <QSet>
#include <QStringList>
#include <QTimer>

namespace
{

// Walks the PAM service used by polkit and the files it includes, looking for
// any of the given module names.
bool pamStackContains(const QString &service, const QStringList &modules, int depth, QSet<QString> &visited)
{
    if (depth > 4 || visited.contains(service)) {
        return false;
    }
    visited.insert(service);

    // PAM looks in /etc/pam.d first and falls back to the vendor directory,
    // which is where Fedora installs polkit-1.
    static const QStringList pamDirs = {
        QStringLiteral("/etc/pam.d/"),
        QStringLiteral("/usr/lib/pam.d/"),
    };
    QFile file;
    bool opened = false;
    for (const QString &dir : pamDirs) {
        file.setFileName(dir + service);
        if (file.open(QIODevice::ReadOnly | QIODevice::Text)) {
            opened = true;
            qDebug() << "Reading PAM service" << file.fileName();
            break;
        }
    }
    if (!opened) {
        qDebug() << "PAM service" << service << "not found";
        return false;
    }

    static const QRegularExpression includeRe(QStringLiteral("(?:^|\\s)(?:-?@?include|substack)\\s+(\\S+)"),
                                              QRegularExpression::CaseInsensitiveOption);

    const QStringList lines = QString::fromLocal8Bit(file.readAll()).split(QLatin1Char('\n'));
    for (const QString &line : lines) {
        const QString trimmed = line.trimmed();
        // Ignore blank lines and commented-out modules.
        if (trimmed.isEmpty() || trimmed.startsWith(QLatin1Char('#'))) {
            continue;
        }

        const QString lower = trimmed.toLower();
        for (const QString &module : modules) {
            if (lower.contains(module)) {
                return true;
            }
        }

        const auto match = includeRe.match(trimmed);
        if (match.hasMatch() && pamStackContains(match.captured(1), modules, depth + 1, visited)) {
            return true;
        }
    }
    return false;
}

bool pamStackEnablesBiometrics(const QString &service, int depth, QSet<QString> &visited)
{
    static const QStringList modules = {QStringLiteral("pam_fprintd"), QStringLiteral("howdy")};
    return pamStackContains(service, modules, depth, visited);
}

// pam_fprintd and howdy report their failures through the PAM conversation,
// so the messages the agent receives describe the biometric device rather
// than the polkit action.
bool isBiometricFailureMessage(const QString &message)
{
    static const QRegularExpression re(QStringLiteral("finger|fprint|howdy|biometric|camera|\\biris\\b|\\bface\\b"),
                                       QRegularExpression::CaseInsensitiveOption);
    return re.match(message).hasMatch();
}

} // namespace

bool QuickAuthDialog::pamBiometricsConfigured()
{
    QSet<QString> visited;
    const bool configured = pamStackEnablesBiometrics(QStringLiteral("polkit-1"), 0, visited);
    qDebug() << "PAM biometric authentication configured:" << configured;
    return configured;
}

// A local password check would skip these modules, so parallel password
// verification is disabled when the PAM stack expects another factor.
bool QuickAuthDialog::pamStackUsesAdditionalFactors()
{
    const bool configured = [] {
        static const QStringList modules = {
            QStringLiteral("pam_google_authenticator"),
            QStringLiteral("pam_u2f"),
            QStringLiteral("pam_pkcs11"),
            QStringLiteral("pam_oath"),
            QStringLiteral("pam_duo"),
            QStringLiteral("pam_radius"),
            QStringLiteral("pam_sss"),
            QStringLiteral("pam_winbind"),
            QStringLiteral("pam_krb5"),
            QStringLiteral("pam_tacplus"),
            QStringLiteral("pam_webauthn"),
            QStringLiteral("pam_yubico"),
        };
        QSet<QString> visited;
        return pamStackContains(QStringLiteral("polkit-1"), modules, 0, visited);
    }();
    qDebug() << "PAM additional authentication factors configured:" << configured;
    return configured;
}

QuickAuthDialog::QuickAuthDialog(const QString &actionId,
                                 const QString &message,
                                 [[maybe_unused]] const PolkitQt1::Details &details,
                                 const PolkitQt1::Identity::List &identities)
    : QObject(nullptr)
    , m_actionId(actionId)
    , m_config("uacpolkitagentrc")
{
    m_biometricAvailable = pamBiometricsConfigured();

    auto engine = new QQmlApplicationEngine(this);
    QVariantMap props = {
        {"mainText", message},
        {"sevenLike", m_config.group("General").readEntry("sevenLike", true)},
        {"biometricAvailable", m_biometricAvailable},
    };

    const auto actions = PolkitQt1::Authority::instance()->enumerateActionsSync();
    for (const PolkitQt1::ActionDescription &desc : actions) {
        if (actionId == desc.actionId()) {
            qDebug() << "Action description has been found";
            props.insert("descriptionString", desc.description());
            props.insert("descriptionActionId", desc.actionId());
            props.insert("descriptionVendorName", desc.vendorName());
            props.insert("descriptionVendorUrl", desc.vendorUrl());
            props.insert("descriptionIcon", desc.iconName());
            break;
        }
    }

    engine->setInitialProperties(props);
    engine->rootContext()->setContextObject(new KLocalizedQmlContext(engine));

    if (KRuntimePlatform::runtimePlatform().contains("phone")) {
        // If this is Plasma Mobile
        engine->load("qrc:/qml/MobileQuickAuthDialog.qml");
    } else {
        // If this is Plasma Desktop, or other platforms
        engine->load("qrc:/qml/QuickAuthDialog.qml");
    }

    if (engine->rootObjects().isEmpty()) {
        // constFirst() on an empty list would be a silent segfault. The QML
        // engine has already printed the actual error right above this line.
        qFatal("Failed to load the authentication dialog QML, aborting");
    }

    m_theDialog = qobject_cast<QQuickWindow *>(engine->rootObjects().constFirst());
    if (!m_theDialog) {
        qFatal("Failed to cast QML root object to QQuickWindow, aborting");
    }

    auto idents = qobject_cast<IdentitiesModel *>(m_theDialog->property("identitiesModel").value<QObject *>());
    if (!idents) {
        qFatal("Failed to obtain IdentitiesModel from QML dialog, aborting");
    }
    idents->setIdentities(identities, false);
    if (!identities.isEmpty()) {
        int initialIndex = std::max(0, idents->indexForUser(KUser().loginName()));
        m_theDialog->setProperty("identitiesCurrentIndex", initialIndex);
    }

    // listen for dialog accept/reject
    connect(m_theDialog, SIGNAL(accept()), this, SIGNAL(okClicked()));
    connect(m_theDialog, SIGNAL(reject()), this, SIGNAL(rejected()));
    connect(m_theDialog, SIGNAL(userSelected()), this, SIGNAL(userSelected()));
}

enum KirigamiInlineMessageTypes { Information = 0, Positive = 1, Warning = 2, Error = 3 };

QString QuickAuthDialog::actionId() const
{
    return m_actionId;
}

QString QuickAuthDialog::password() const
{
    if (!m_theDialog) {
        return {};
    }
    return m_theDialog->property("password").toString();
}

void QuickAuthDialog::showError(const QString &message)
{
    if (!m_theDialog) {
        return;
    }
    if (m_biometricAvailable && isBiometricFailureMessage(message)) {
        // Do not leak the PAM module's untranslated wording; show a localized
        // biometric failure notice below the password field instead.
        showBiometricError();
        return;
    }
    m_theDialog->setProperty("inlineMessageType", Error);
    m_theDialog->setProperty("inlineMessageText", message);
    if (m_passwordlessAccount) {
        // Keep the reason visible; the generic failure notice would otherwise
        // only appear after the whole PAM stack has finished.
        m_theDialog->setProperty("pamMessage", message);
    }
}

void QuickAuthDialog::showBiometricError()
{
    if (!m_theDialog) {
        return;
    }
    QMetaObject::invokeMethod(m_theDialog, "biometricAuthenticationFailure", Qt::QueuedConnection);
}

void QuickAuthDialog::setBiometricAvailable(bool available)
{
    m_biometricAvailable = available;
    if (m_theDialog) {
        m_theDialog->setProperty("biometricAvailable", available);
    }
}

void QuickAuthDialog::setPasswordlessAccount(bool passwordless)
{
    m_passwordlessAccount = passwordless;
    if (m_theDialog) {
        m_theDialog->setProperty("passwordlessAccount", passwordless);
    }
}

void QuickAuthDialog::resetPassword()
{
    if (!m_theDialog) {
        return;
    }
    QMetaObject::invokeMethod(m_theDialog, "rejectPassword", Qt::QueuedConnection);
}

void QuickAuthDialog::showInfo(const QString &message)
{
    if (!m_theDialog) {
        return;
    }
    m_theDialog->setProperty("inlineMessageType", Information);
    m_theDialog->setProperty("inlineMessageText", message);
    // The desktop dialog has no inline message area, so surface the PAM
    // conversation as well. A passwordless confirmation keeps PAM running
    // until pam_fprintd/howdy reports back, and without this text the dialog
    // would look unresponsive while the biometric prompt is pending.
    m_theDialog->setProperty("pamMessage", message);
}

PolkitQt1::Identity QuickAuthDialog::adminUserSelected() const
{
    if (!m_theDialog) {
        return {};
    }
    return PolkitQt1::Identity::fromString(m_theDialog->property("selectedIdentity").toString());
}

void QuickAuthDialog::authenticationFailure()
{
    if (!m_theDialog) {
        return;
    }
    // Use QMetaObject::invokeMethod instead of the deprecated
    // QTimer::singleShot(receiver, SLOT(...)) form.  The QML-side
    // authenticationFailure() is a QML function, not a C++ slot, so it
    // can only be reached through the string-based meta-object lookup.
    QMetaObject::invokeMethod(m_theDialog, "authenticationFailure", Qt::QueuedConnection);
}

void QuickAuthDialog::show()
{
    if (!m_theDialog) {
        return;
    }
    KNotification *notification = new KNotification("authenticate");
    notification->setText(i18n("Authentication Required"));
    notification->sendEvent();
    QTimer::singleShot(0, m_theDialog, &QWindow::show);
}

void QuickAuthDialog::hide()
{
    if (!m_theDialog) {
        return;
    }
    QTimer::singleShot(0, m_theDialog, &QWindow::hide);
}

void QuickAuthDialog::request([[maybe_unused]] const QString &request, [[maybe_unused]] bool echo)
{
    if (!m_theDialog) {
        return;
    }
    // QML-side request() is a QML function — use invokeMethod, not SLOT().
    QMetaObject::invokeMethod(m_theDialog, "request", Qt::QueuedConnection);
}

#include "moc_QuickAuthDialog.cpp"
