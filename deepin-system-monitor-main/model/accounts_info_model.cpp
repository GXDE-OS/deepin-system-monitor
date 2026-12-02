// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "accounts_info_model.h"
#include "ddlog.h"
#include <QDBusReply>
#include <QDBusPendingReply>
#include <QDBusConnectionInterface>
#include <QDebug>
#include <QFile>
#include <QProcess>
#include <pwd.h>
#include <unistd.h>

using namespace DDLog;

#define PKEXEC_PATH "/usr/bin/pkexec"
#define PKILL_PATH "/usr/bin/pkill"

const QString LoginService = "org.freedesktop.login1";
const QString LoginPath = "/org/freedesktop/login1";
const QString LoginInterface = "org.freedesktop.login1.Manager";

namespace {

struct AccountsEndpoint {
    QString service;
    QString path;
    QString interface;
    QString userInterface;
    QString controlCenterService;
    QString controlCenterPath;
    QString controlCenterInterface;
    // v23 的 ShowPage 只接受模块名，v20 还需要页面名
    bool controlCenterShowPageWithPage;
};

const AccountsEndpoint AccountsEndpointV23 {
    QStringLiteral("org.deepin.dde.Accounts1"),
    QStringLiteral("/org/deepin/dde/Accounts1"),
    QStringLiteral("org.deepin.dde.Accounts1"),
    QStringLiteral("org.deepin.dde.Accounts1.User"),
    QStringLiteral("org.deepin.dde.ControlCenter1"),
    QStringLiteral("/org/deepin/dde/ControlCenter1"),
    QStringLiteral("org.deepin.dde.ControlCenter1"),
    false
};

const AccountsEndpoint AccountsEndpointV20 {
    QStringLiteral("com.deepin.daemon.Accounts"),
    QStringLiteral("/com/deepin/daemon/Accounts"),
    QStringLiteral("com.deepin.daemon.Accounts"),
    QStringLiteral("com.deepin.daemon.Accounts.User"),
    QStringLiteral("com.deepin.dde.ControlCenter"),
    QStringLiteral("/com/deepin/dde/ControlCenter"),
    QStringLiteral("com.deepin.dde.ControlCenter"),
    true
};

bool isAccountsServiceRegistered(const QString &service)
{
    QDBusConnectionInterface *bus = QDBusConnection::systemBus().interface();
    return bus && bus->isServiceRegistered(service).value();
}

// 部分发行版（如 GXDE）系统版本号已高于 20，但账户服务仍为 v20 接口，
// 因此以系统总线上实际注册的服务名选择接口，避免取到不存在的服务导致用户列表为空。
const AccountsEndpoint &accountsEndpoint()
{
    static const AccountsEndpoint endpoint = [] {
        if (isAccountsServiceRegistered(AccountsEndpointV23.service))
            return AccountsEndpointV23;
        if (isAccountsServiceRegistered(AccountsEndpointV20.service))
            return AccountsEndpointV20;
        return AccountsEndpointV23;
    }();
    return endpoint;
}

} // namespace

AccountsInfoModel::AccountsInfoModel(QObject *parent)
    : QObject(parent)
    , m_accountsInter(new QDBusInterface(accountsEndpoint().service,
                                         accountsEndpoint().path,
                                         accountsEndpoint().interface,
                                         QDBusConnection::systemBus(), this))
    , m_LoginInter(new QDBusInterface(LoginService, LoginPath, LoginInterface,
                                      QDBusConnection::systemBus(), this))
    , m_currentUserType(-1)
{
    qDBusRegisterMetaType<SessionInfo>();
    qDBusRegisterMetaType<SessionInfoList>();
    struct passwd *pws;
    pws = getpwuid(getuid());
    m_currentUserName = QString(pws->pw_name);
    //获取online userList
    updateUserOnlineStatus();

    QStringList userList = m_accountsInter->property("UserList").toStringList();
    updateUserList(userList);

    QDBusConnection::systemBus().connect(accountsEndpoint().service, accountsEndpoint().path, accountsEndpoint().interface, "UserListChanged",
                                         this, SLOT(onUserListChanged(QStringList)));
    QDBusConnection::systemBus().connect(LoginService, LoginPath, LoginInterface, "SessionNew",
                                         this, SLOT(onSessionNew(QString, QDBusObjectPath)));
    QDBusConnection::systemBus().connect(LoginService, LoginPath, LoginInterface, "SessionRemoved",
                                         this, SLOT(onSessionRemoved(QString, QDBusObjectPath)));
}

AccountsInfoModel::~AccountsInfoModel()
{
    qDeleteAll(m_userMap.values());
    m_userMap.clear();
}

void AccountsInfoModel::onUserListChanged(const QStringList &userPathList)
{
    updateUserList(userPathList);
    qCInfo(app) << "get update:" << userPathList;
}

void AccountsInfoModel::onSessionNew(const QString &in0, const QDBusObjectPath &in1)
{
    Q_UNUSED(in0);
    Q_UNUSED(in1);
    updateUserOnlineStatus();
}

void AccountsInfoModel::onSessionRemoved(const QString &in0, const QDBusObjectPath &in1)
{
    Q_UNUSED(in0);
    Q_UNUSED(in1);
    updateUserOnlineStatus();
}

void AccountsInfoModel::updateUserList(const QStringList &userPathList)
{
    // 释放构造对象
    qDeleteAll(m_userMap.values());
    m_userMap.clear();

    for (QString userPath : userPathList) {
        QDBusInterface *userDBus = new QDBusInterface(accountsEndpoint().service, userPath, accountsEndpoint().userInterface, QDBusConnection::systemBus(), this);
        User *newUser = new User;

        newUser->setName(userDBus->property("UserName").toString());
        newUser->setFullname(userDBus->property("FullName").toString());
        newUser->setIconFile(userDBus->property("IconFile").toString());
        newUser->setUserType(userDBus->property("AccountType").toInt());
        newUser->setUserUid(userDBus->property("Uid").toString());

        //当前用户
        if (newUser->name() == m_currentUserName) {
            newUser->setIsCurrentUser(true);
            m_currentUserType = newUser->userType();
            qCInfo(app) << "Current user type set to:" << m_currentUserType;
        }
        m_userMap.insert(newUser->name(), newUser);

        delete userDBus;
    }
}

void AccountsInfoModel::updateUserOnlineStatus()
{
    m_onlineUsers.clear();

    // 获取SessionList
    QDBusPendingReply<SessionInfoList> reply = m_LoginInter->asyncCall(QStringLiteral("ListSessions"));
    reply.waitForFinished();
    if (reply.isValid()) {
        m_sessionList = reply.value();
        qCInfo(app) << "Retrieved" << m_sessionList.size() << "active sessions";
    } else {
        qCWarning(app) << "Failed to retrieve session list:" << reply.error().message();
    }
    
    for (auto session : m_sessionList) {
        m_onlineUsers << session.userName;
    }

    Q_EMIT signalUserOnlineStatusUpdated();
}

QList<User *> AccountsInfoModel::userList() const
{
    QList<User *> onlineUsers;
    //筛选已登录用户
    for (auto user : m_userMap.values()) {
        if (m_onlineUsers.contains(user->name())) {
            user->setOnline(true);
            onlineUsers << user;
        }
    }

    return onlineUsers;
}

User::UserType AccountsInfoModel::getCurrentUserType() const
{
    if (m_currentUserType == -1) {
        return User::UserType::Customized;
    } else if (m_currentUserType == 0) {
        return User::UserType::StandardUser;
    } else if (m_currentUserType == 1) {
        return User::UserType::Administrator;
    } else {
        return User::UserType::StandardUser;
    }
}

bool AccountsInfoModel::lockSessionByUserName(const QString &userName)
{
    qCInfo(app) << "Attempting to lock session for user:" << userName;
    if (m_sessionList.size() > 0) {
        for (SessionInfo si : m_sessionList) {
            if (si.userName == userName) {
                m_LoginInter->call("LockSession", si.sessionId);
                return true;
            }
        }
        qCWarning(app) << "Cannot find session for username:" << userName;
        return false;
    } else {
        qCWarning(app) << "No active sessions found";
        return false;
    }
}

bool AccountsInfoModel::activateSessionByUserName(const QString &userName)
{
    qCInfo(app) << "Attempting to activate session for user:" << userName;
    if (m_sessionList.size() > 0) {
        for (SessionInfo si : m_sessionList) {
            if (si.userName == userName) {

                m_LoginInter->call("ActivateSession", si.sessionId);
                return true;
            }
        }
        qCWarning(app) << "Cannot find session for username:" << userName;
        return false;
    } else {
        qCWarning(app) << "No active sessions found";
        return false;
    }
}

bool AccountsInfoModel::LogoutByUserName(const QString &userName)
{
    qCInfo(app) << "Attempting to logout user:" << userName;
    if (userName == m_currentUserName) {
        if (m_sessionList.size() > 0) {
            qCInfo(app) << "Processing logout for current user";
            for (SessionInfo si : m_sessionList) {
                if (si.userName == userName) {
                    qCInfo(app) << "Found session for current user:" << userName << "Session ID:" << si.sessionId;
                    return true;
                }
            }
            qCWarning(app) << "Cannot find session for current username:" << userName;
        } else {
            qCWarning(app) << "No active sessions found for logout";
        }
    } else {
        QStringList params;

        // check pkexec existance
        if (!QFile::exists({ PKEXEC_PATH })) {
            qCWarning(app) << "pkexec not found at:" << PKEXEC_PATH;
            return false;
        }

        // check kill existance
        if (!QFile::exists({ PKILL_PATH })) {
            qCWarning(app) << "pkill not found at:" << PKILL_PATH;
            return false;
        }

        params << QString(PKILL_PATH) << QString("-u") << userName;
        qCInfo(app) << "Executing pkexec with params:" << params.join(" ");

        QProcess proc;
        proc.start({ PKEXEC_PATH }, params);
        proc.waitForFinished();
        return true;
    }
    return false;
}

void AccountsInfoModel::EditAccount()
{
    qCInfo(app) << "Opening account settings";
    const AccountsEndpoint &endpoint = accountsEndpoint();
    if (!m_controlInter) {
        m_controlInter = new QDBusInterface(endpoint.controlCenterService,
                                            endpoint.controlCenterPath,
                                            endpoint.controlCenterInterface,
                                            QDBusConnection::sessionBus(), this);
    }
    if (m_controlInter) {
        if (endpoint.controlCenterShowPageWithPage) {
            qCInfo(app) << "Using old version interface (v20)";
            m_controlInter->call("ShowPage", "accounts", "Accounts Detail");
        } else {
            qCInfo(app) << "Using new version interface (v23)";
            m_controlInter->call("ShowPage", "accounts");
        }
    } else {
        qCWarning(app) << "Control center interface not available";
    }
}
