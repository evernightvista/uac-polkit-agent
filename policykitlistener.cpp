/*  This file is part of the KDE project
    SPDX-FileCopyrightText: 2009 Jaroslav Reznik <jreznik@redhat.com>
    SPDX-FileCopyrightText: 2023 Kai Uwe Broulik <kde@broulik.de>

    SPDX-License-Identifier: GPL-2.0-or-later
*/

#include <QDBusConnection>
#include <QDebug>
#include <QFileInfo>
#include <QGuiApplication>
#include <QProcess>
#include <QQmlEngine>
#include <QStringList>
#include <QTimer>

#include <KLocalizedString>
#include <KUser>
#include <KWindowSystem>
#include <KX11Extras>

#include <PolkitQt1/ActionDescription>
#include <PolkitQt1/Agent/Session>
#include <PolkitQt1/Details>
#include <PolkitQt1/Identity>
#include <PolkitQt1/Subject>
#include <QDebug>

#include "IdentitiesModel.h"
#include "QuickAuthDialog.h"
#include "policykitlistener.h"
#include "polkit1authagentadaptor.h"

namespace
{

// unix_chkpwd is the setuid/setgid helper pam_unix uses for unprivileged
// password checks. Calling it lets the agent verify a password in parallel
// with the PAM session that may be blocked waiting on fprintd/howdy.
QString unixChkpwdPath()
{
    static const QString path = [] {
        const QStringList candidates = {
            QStringLiteral("/usr/sbin/unix_chkpwd"),
            QStringLiteral("/sbin/unix_chkpwd"),
            QStringLiteral("/usr/bin/unix_chkpwd"),
            QStringLiteral("/usr/libexec/unix_chkpwd"),
        };
        for (const QString &candidate : candidates) {
            const QFileInfo info(candidate);
            // Only trust a root-owned helper from a fixed path.
            if (info.isFile() && info.isExecutable() && info.ownerId() == 0) {
                return candidate;
            }
        }
        return QString();
    }();
    return path;
}

bool isCurrentUserIdentity(const PolkitQt1::Identity &identity)
{
    static const QString prefix = QStringLiteral("unix-user:");
    const QString id = identity.toString();
    return id.startsWith(prefix) && id.mid(prefix.size()) == KUser().loginName();
}

// Checks that the account exists in the local password database and that it
// has not expired, using the same helper pam_unix relies on. Users coming from
// SSSD/LDAP are left to PAM, since unix_chkpwd cannot verify their passwords.
bool localPasswordDatabaseHasUser(const QString &login)
{
    const QString helper = unixChkpwdPath();
    if (helper.isEmpty() || login.isEmpty()) {
        return false;
    }

    QProcess process;
    process.start(helper, {login, QStringLiteral("chkexpiry")});
    if (!process.waitForFinished(1000)) {
        process.kill();
        process.waitForFinished();
        return false;
    }

    return process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0;
}

// shadow-utils' passwd is setuid root and reports the password status of the
// current user as "NP" when no password is set at all. Unlike checking an empty
// password against the hash, this also works for administrators whose account
// is passwordless, which is the only case where polkit accepts a confirmation.
bool localAccountHasEmptyPassword(const QString &login)
{
    if (login.isEmpty()) {
        return false;
    }

    QProcess process;
    process.start(QStringLiteral("/usr/bin/passwd"), {QStringLiteral("-S"), login});
    if (!process.waitForFinished(2000)) {
        process.kill();
        process.waitForFinished();
        return false;
    }

    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
        return false;
    }

    const QStringList fields = QString::fromLocal8Bit(process.readAllStandardOutput()).trimmed().split(QLatin1Char(' '), Qt::SkipEmptyParts);
    const bool passwordless = fields.size() >= 2 && fields.at(1) == QLatin1String("NP");
    qDebug() << "Local account has no password:" << passwordless;
    return passwordless;
}

} // namespace

PolicyKitListener::PolicyKitListener(QObject *parent)
    : Listener(parent)
    , m_inProgress(false)
    , m_gainedAuthorization(false)
    , m_wasCancelled(false)
    , m_numTries(0)
    , m_result(nullptr)
    , m_selectedUser(nullptr)
{
    (void)new Polkit1AuthAgentAdaptor(this);

    if (!QDBusConnection::sessionBus().registerObject("/org/kde/Polkit1AuthAgent",
                                                      this,
                                                      QDBusConnection::ExportScriptableSlots | QDBusConnection::ExportScriptableProperties
                                                          | QDBusConnection::ExportAdaptors)) {
        qWarning() << "Could not initiate DBus helper!";
    }

    qmlRegisterType<IdentitiesModel>("org.kde.polkitkde", 1, 0, "IdentitiesModel");
    qmlRegisterUncreatableType<PolkitQt1::ActionDescription>("org.kde.polkitkde", 1, 0, "ActionDescription", "nope!");

    qDebug() << "Listener online";
}

PolicyKitListener::~PolicyKitListener()
{
}

void PolicyKitListener::setWIdForAction(const QString &action, qulonglong wID)
{
    // For compatibility.
    setWindowHandleForAction(action, QString::number(wID));
}

void PolicyKitListener::setWindowHandleForAction(const QString &action, const QString &handle)
{
    m_windowHandles[action] = handle;

    handleParentWindow(action, handle);
}

void PolicyKitListener::setActivationTokenForAction(const QString &action, const QString &token)
{
    if (KWindowSystem::isPlatformWayland()) {
        // On X we just forceActivateWindow, no need to store the token.
        m_activationTokens[action] = token;
        handleWaylandActivation(action, token);
    }
}

void PolicyKitListener::initiateAuthentication(const QString &actionId,
                                               const QString &message,
                                               const QString &iconName,
                                               const PolkitQt1::Details &details,
                                               const QString &cookie,
                                               const PolkitQt1::Identity::List &identities,
                                               PolkitQt1::Agent::AsyncResult *result)
{
    // The auth action might set any random old icon; all we really want here is a nice
    // generic "lock" icon, so we hardcode it and ignore the icon from the auth action.
    Q_UNUSED(iconName);

    qDebug() << "Initiating authentication";

    if (m_inProgress) {
        result->setError(i18n("Another client is already authenticating, please try again later."));
        result->setCompleted();
        qDebug() << "Another client is already authenticating, please try again later.";
        return;
    }

    if (identities.isEmpty()) {
        result->setError(i18nc("Error response when polkit calls us with an empty list of identities", "No user to authenticate as. Please check your system configuration."));
        result->setCompleted();
        qWarning() << "No user to authenticate as. Please check your system configuration.";
        return;
    }

    m_identities = identities;
    m_cookie = cookie;
    m_result = result;
    m_session.clear();

    m_inProgress = true;
    // Reset the per-authentication state here as well: a passwordless dialog
    // never calls tryAgain(), which used to be the only place that cleared
    // these flags. A stale m_wasCancelled from the previous dialog made the
    // Yes button silently do nothing.
    m_gainedAuthorization = false;
    m_wasCancelled = false;
    m_passwordTries = 0;
    m_sessionRequestedPassword = false;
    m_pendingResponseValid = false;
    m_pendingResponse.clear();
    stopPasswordCheck();

    const QString parentHandle = m_windowHandles.value(actionId);
    const QString activationToken = m_activationTokens.value(actionId);

    m_dialog = new QuickAuthDialog(actionId, message, details, identities);

    if (!parentHandle.isEmpty()) {
        handleParentWindow(actionId, parentHandle);
    }

    connect(m_dialog.data(), SIGNAL(okClicked()), SLOT(dialogAccepted()));
    connect(m_dialog.data(), SIGNAL(rejected()), SLOT(dialogCanceled()));
    connect(m_dialog.data(), SIGNAL(userSelected()), SLOT(userSelected()));

    if (identities.length() == 1) {
        m_selectedUser = identities[0];
    } else {
        m_selectedUser = m_dialog.data()->adminUserSelected();
    }

    m_numTries = 0;
    updateBiometricAvailability();
    updatePasswordlessState();

    m_dialog->show();

    if (KWindowSystem::isPlatformWayland()) {
        if (!activationToken.isEmpty()) {
            handleWaylandActivation(actionId, activationToken);
        }
    } else if (KWindowSystem::isPlatformX11()) {
        KX11Extras::forceActiveWindow(m_dialog->windowHandle()->winId());
    }

    updatePasswordMode();
    // A passwordless account only confirms the action, so the PAM session must
    // not be started before the user clicks Yes: pam_unix would accept the
    // empty password and grant the authorization without any confirmation.
    // The same holds for identities that are not the current user, whose
    // password state cannot be inspected locally.
    if (!m_passwordlessAccount && isCurrentUserIdentity(m_selectedUser)) {
        tryAgain();
    }
}

bool PolicyKitListener::updateBiometricAvailability()
{
    m_pamBiometrics = QuickAuthDialog::pamBiometricsConfigured();
    if (!m_dialog.isNull()) {
        m_dialog->setBiometricAvailable(m_pamBiometrics);
    }
    return m_pamBiometrics;
}

bool PolicyKitListener::updatePasswordlessState()
{
    const QString login = KUser().loginName();
    m_passwordlessAccount = !login.isEmpty() && isCurrentUserIdentity(m_selectedUser) && localPasswordDatabaseHasUser(login)
        && !QuickAuthDialog::pamStackUsesAdditionalFactors() && localAccountHasEmptyPassword(login);
    if (!m_dialog.isNull()) {
        m_dialog->setPasswordlessAccount(m_passwordlessAccount);
    }
    return m_passwordlessAccount;
}

void PolicyKitListener::updatePasswordMode()
{
    const QString login = KUser().loginName();
    m_localPasswordMode = !m_dialog.isNull() && m_dialog->biometricAvailable() && !login.isEmpty()
        && !QuickAuthDialog::pamStackUsesAdditionalFactors() && isCurrentUserIdentity(m_selectedUser) && localPasswordDatabaseHasUser(login);
    m_sessionRequestedPassword = false;
    m_passwordTries = 0;
}

void PolicyKitListener::handleParentWindow(const QString &action, const QString &handle)
{
    if (!m_dialog || m_dialog->actionId() != action) {
        return;
    }

    KWindowSystem::setMainWindow(m_dialog->windowHandle(), handle);
}

void PolicyKitListener::handleWaylandActivation(const QString &action, const QString &token)
{
    if (!m_dialog || m_dialog->actionId() != action) {
        return;
    }

    qputenv("XDG_ACTIVATION_TOKEN", token.toUtf8());
    m_dialog->windowHandle()->requestActivate();
}

void PolicyKitListener::tryAgain()
{
    qDebug() << "Trying again";
    m_wasCancelled = false;

    // We will create new session only when some user is selected
    if (m_selectedUser.isValid()) {
        m_session = new Session(m_selectedUser, m_cookie, m_result);
        // clang-format off
        connect(m_session.data(), SIGNAL(request(QString,bool)), this, SLOT(request(QString,bool)));
        connect(m_session.data(), SIGNAL(completed(bool)), this, SLOT(completed(bool)));
        connect(m_session.data(), SIGNAL(showError(QString)), this, SLOT(showError(QString)));
        connect(m_session.data(), SIGNAL(showInfo(QString)), this, SLOT(showInfo(QString)));
        // clang-format on

        m_session.data()->initiate();
    }
}

void PolicyKitListener::finishObtainPrivilege()
{
    qDebug() << "Finishing obtaining privileges";

    stopPasswordCheck();

    // Number of tries increase only when some user is selected
    if (m_selectedUser.isValid()) {
        m_numTries++;
    }

    if (!m_gainedAuthorization && !m_wasCancelled && !m_dialog.isNull()) {
        m_dialog.data()->authenticationFailure();

        if (m_numTries < 3) {
            if (!m_session.isNull()) {
                m_session.data()->deleteLater();
            }

            tryAgain();
            return;
        }
    }

    if (!m_session.isNull()) {
        m_session->disconnect(this);
        m_session->cancel();
        m_session->result()->setCompleted();
        m_session->deleteLater();
        m_session = nullptr;
    } else if (m_result) {
        m_result->setCompleted();
    }

    if (!m_dialog.isNull()) {
        m_dialog.data()->hide();
        m_dialog.data()->deleteLater();
    }

    m_inProgress = false;

    qDebug() << "Finish obtain authorization:" << m_gainedAuthorization;
}

bool PolicyKitListener::initiateAuthenticationFinish()
{
    qDebug() << "Finishing authentication";
    return true;
}

void PolicyKitListener::cancelAuthentication()
{
    qDebug() << "Cancelling authentication";

    m_wasCancelled = true;
    finishObtainPrivilege();
}

void PolicyKitListener::request(const QString &request, bool echo)
{
    qDebug() << "Request: " << request << " echo: " << echo;

    if (m_pendingResponseValid) {
        // The action was confirmed before the session existed; answer the
        // first PAM question (the password prompt) with the stored response.
        m_pendingResponseValid = false;
        if (!m_session.isNull()) {
            m_session->setResponse(m_pendingResponse);
        }
        m_pendingResponse.clear();
        return;
    }

    m_sessionRequestedPassword = true;

    // In parallel mode the dialog owns the password field; PAM reaching its
    // password prompt must not clear what the user typed.
    if (m_localPasswordMode) {
        return;
    }

    if (!m_dialog.isNull()) {
        m_dialog.data()->request(request, echo);
    }
}

void PolicyKitListener::completed(bool gainedAuthorization)
{
    qDebug() << "Completed: " << gainedAuthorization;

    if (!m_inProgress || m_wasCancelled) {
        return;
    }

    if (m_localPasswordMode && m_passwordResponsePending) {
        m_passwordResponsePending = false;
        if (!gainedAuthorization) {
            passwordVerificationFinished(false, QString());
            return;
        }
    }

    if (m_localPasswordMode && !gainedAuthorization) {
        // The PAM session is only used for biometrics here. Keep the dialog
        // open so the password path stays available, and re-arm biometrics a
        // few times before giving up on them.
        m_numTries++;
        if (!m_dialog.isNull()) {
            m_dialog.data()->showBiometricError();
        }

        if (m_numTries < 3) {
            restartSession();
        } else if (!m_session.isNull()) {
            m_session->disconnect(this);
            m_session->cancel();
            m_session->deleteLater();
            m_session = nullptr;
        }
        return;
    }

    m_gainedAuthorization = gainedAuthorization;

    finishObtainPrivilege();
}

void PolicyKitListener::showError(const QString &text)
{
    qDebug() << "Error: " << text;
    if (!m_dialog.isNull()) {
        m_dialog.data()->showError(text);
    }
}

void PolicyKitListener::showInfo(const QString &text)
{
    qDebug() << "Info: " << text;
    if (!m_dialog.isNull()) {
        m_dialog.data()->showInfo(text);
    }
}

void PolicyKitListener::dialogAccepted()
{
    qDebug() << "Dialog accepted";

    if (m_dialog.isNull()) {
        return;
    }

    const QString password = m_dialog.data()->password();

    if (m_passwordlessAccount) {
        // Nothing to type: the empty password is answered to PAM only after the
        // user confirmed the action with the Yes button.
        if (!m_passwordCheckRunning) {
            finishPasswordAuthentication(QString());
        }
        return;
    }

    if (m_localPasswordMode) {
        // Pre-check the password locally, then authorize through a dedicated
        // polkit PAM session running alongside the biometric session.
        if (m_passwordCheckRunning) {
            return;
        }
        // unix_chkpwd is invoked with "nonull", so an empty password can never
        // succeed. Report it as a failed attempt instead of silently ignoring
        // the request, which would leave the dialog looking unresponsive.
        if (password.isEmpty()) {
            passwordVerificationFinished(false, QString());
            return;
        }
        verifyPassword(password);
        return;
    }

    if (m_session.isNull()) {
        // The PAM session was deferred until the user confirmed the action.
        // Start it now and hand the password to PAM as soon as it asks.
        m_pendingResponse = password;
        m_pendingResponseValid = true;
        tryAgain();
        return;
    }

    m_session.data()->setResponse(password);
}

void PolicyKitListener::dialogCanceled()
{
    qDebug() << "Dialog cancelled";

    m_wasCancelled = true;
    if (!m_session.isNull()) {
        m_session.data()->cancel();
    }

    finishObtainPrivilege();
}

void PolicyKitListener::userSelected()
{
    if (m_dialog.isNull()) {
        return;
    }
    m_selectedUser = m_dialog.data()->adminUserSelected();
    stopPasswordCheck();
    updateBiometricAvailability();
    updatePasswordlessState();
    updatePasswordMode();
    m_numTries = 0;
    // Switching to a passwordless identity skips tryAgain(), so clear the
    // cancelled flag here as well.
    m_wasCancelled = false;
    m_dialog.data()->resetPassword();
    // If some user is selected we must destroy existing session
    if (!m_session.isNull()) {
        m_session->disconnect(this);
        m_session->cancel();
        m_session->deleteLater();
        m_session = nullptr;
    }
    m_pendingResponseValid = false;
    m_pendingResponse.clear();
    // Only the current user's account can be inspected locally, so for every
    // other identity the PAM session waits for the Yes button. Otherwise
    // selecting a passwordless account would be authorized immediately,
    // because pam_unix accepts a blank password without prompting.
    if (!m_passwordlessAccount && isCurrentUserIdentity(m_selectedUser)) {
        tryAgain();
    }
}

void PolicyKitListener::verifyPassword(const QString &password)
{
    const QString helper = unixChkpwdPath();
    if (helper.isEmpty()) {
        // No helper available: let a polkit PAM session verify the password.
        finishPasswordAuthentication(password);
        return;
    }

    m_passwordCheckRunning = true;

    auto *process = new QProcess(this);
    m_passwordProcess = process;

    connect(process, &QProcess::started, process, [process, password] {
        // pam_unix feeds the helper a NUL-terminated password.
        process->write(password.toUtf8());
        process->write("\0", 1);
        process->closeWriteChannel();
    });

    connect(process, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this, process, password](int exitCode, QProcess::ExitStatus exitStatus) {
                process->deleteLater();
                if (m_passwordProcess == process) {
                    m_passwordProcess = nullptr;
                }
                m_passwordCheckRunning = false;

                if (exitStatus != QProcess::NormalExit) {
                    // The helper crashed or was killed; let PAM handle it.
                    finishPasswordAuthentication(password);
                    return;
                }

                if (exitCode == 9 || exitCode == 10) {
                    // The account is not in the local password database (for
                    // example an SSSD user); hand the password to PAM instead.
                    finishPasswordAuthentication(password);
                    return;
                }

                passwordVerificationFinished(exitCode == 0, password);
            });

    connect(process, &QProcess::errorOccurred, this, [this, process, password](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart) {
            return;
        }
        process->deleteLater();
        if (m_passwordProcess == process) {
            m_passwordProcess = nullptr;
        }
        m_passwordCheckRunning = false;
        finishPasswordAuthentication(password);
    });

    QTimer::singleShot(10000, process, [process] {
        if (process->state() != QProcess::NotRunning) {
            process->kill();
        }
    });

    process->start(helper, {KUser().loginName(), QStringLiteral("nonull")});
}

void PolicyKitListener::passwordVerificationFinished(bool success, const QString &password)
{
    if (!m_inProgress) {
        return;
    }

    if (success) {
        finishPasswordAuthentication(password);
        return;
    }

    m_passwordCheckRunning = false;
    m_passwordResponsePending = false;
    m_passwordTries++;
    if (!m_dialog.isNull()) {
        m_dialog.data()->authenticationFailure();
    }

    if (m_passwordTries >= 3) {
        m_wasCancelled = true;
        finishObtainPrivilege();
        return;
    }

    // PAM already moved past biometrics and asked for a password; recreate the
    // session so fingerprint/face authentication becomes available again.
    if (m_sessionRequestedPassword) {
        restartSession();
    }
}

void PolicyKitListener::finishPasswordAuthentication(const QString &password)
{
    if (!m_inProgress || m_wasCancelled || !m_passwordSession.isNull()) {
        qDebug() << "Password authentication not started: inProgress" << m_inProgress << "cancelled" << m_wasCancelled
                 << "session pending" << !m_passwordSession.isNull();
        return;
    }

    m_passwordCheckRunning = true;

    // If the biometric PAM session is already waiting for a password, it can
    // complete the authorization immediately without starting another helper.
    if (m_sessionRequestedPassword && !m_session.isNull()) {
        m_passwordResponsePending = true;
        m_session->setResponse(password);
        return;
    }

    // Keep the biometric session running and use a second trusted polkit
    // helper for the password. In particular, the original helper may still
    // hold the fingerprint reader or camera, allowing this PAM stack to reach
    // its password prompt without waiting for the biometric operation.
    qDebug() << "Starting polkit password session";
    auto *session = new Session(m_selectedUser, m_cookie, m_result);
    m_passwordSession = session;

    connect(session, &Session::request, this, [this, session, password](const QString &, bool) {
        if (m_passwordSession == session) {
            session->setResponse(password);
        }
    });
    connect(session, &Session::showError, this, &PolicyKitListener::showError);
    connect(session, &Session::showInfo, this, &PolicyKitListener::showInfo);
    connect(session, &Session::completed, this, [this, session](bool gainedAuthorization) {
        if (m_passwordSession != session || !m_inProgress || m_wasCancelled) {
            return;
        }

        if (gainedAuthorization) {
            m_gainedAuthorization = true;
            finishObtainPrivilege();
            return;
        }

        session->disconnect(this);
        session->deleteLater();
        m_passwordSession = nullptr;
        passwordVerificationFinished(false, QString());
    });

    session->initiate();
}

void PolicyKitListener::stopPasswordCheck()
{
    if (m_passwordProcess) {
        m_passwordProcess->disconnect(this);
        m_passwordProcess->kill();
        m_passwordProcess->deleteLater();
        m_passwordProcess = nullptr;
    }
    if (!m_passwordSession.isNull()) {
        m_passwordSession->disconnect(this);
        m_passwordSession->cancel();
        m_passwordSession->deleteLater();
        m_passwordSession = nullptr;
    }
    m_passwordCheckRunning = false;
    m_passwordResponsePending = false;
}

void PolicyKitListener::restartSession()
{
    if (!m_session.isNull()) {
        m_session->disconnect(this);
        m_session->cancel();
        m_session->deleteLater();
        m_session = nullptr;
    }
    m_sessionRequestedPassword = false;
    tryAgain();
}

#include "moc_policykitlistener.cpp"
