/*  This file is part of the KDE project
    SPDX-FileCopyrightText: 2021 Aleix Pol Gonzalez <aleixpol@kde.org>
    SPDX-FileCopyrightText: 2023 Devin Lin <devin@kde.org>

    SPDX-License-Identifier: GPL-2.0-or-later
*/

#ifndef QUICKAUTHDIALOG_H
#define QUICKAUTHDIALOG_H

#include <QObject>
#include <QWindow>

#include <PolkitQt1/Details>
#include <PolkitQt1/Identity>

#include <KConfig>

class QuickAuthDialog : public QObject
{
    Q_OBJECT
public:
    QuickAuthDialog(const QString &actionId, const QString &message, const PolkitQt1::Details &details, const PolkitQt1::Identity::List &identities);

    QWindow *windowHandle() const
    {
        return m_theDialog;
    }
    PolkitQt1::Identity adminUserSelected() const;

    QString actionId() const;
    QString password() const;
    bool biometricAvailable() const
    {
        return m_biometricAvailable;
    }
    bool passwordlessAccount() const
    {
        return m_passwordlessAccount;
    }
    void setBiometricAvailable(bool available);
    void setPasswordlessAccount(bool passwordless);
    static bool pamBiometricsConfigured();
    static bool pamStackUsesAdditionalFactors();
    void showError(const QString &message);
    void showInfo(const QString &message);
    void showBiometricError();
    void resetPassword();
    void authenticationFailure();
    void show();
    void hide();
    void request(const QString &request, bool echo);

Q_SIGNALS:
    void okClicked();
    void rejected();
    void userSelected();

private:
    QWindow *m_theDialog = nullptr;
    QString m_actionId;
    KConfig m_config;
    bool m_biometricAvailable = false;
    bool m_passwordlessAccount = false;
};

#endif
