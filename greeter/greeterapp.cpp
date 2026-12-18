/*
SPDX-FileCopyrightText: 2004 Chris Howells <howells@kde.org>
SPDX-FileCopyrightText: 2011 Martin Gräßlin <mgraesslin@kde.org>

SPDX-License-Identifier: GPL-2.0-or-later
*/
#include "greeterapp.h"
#include "kscreensaversettingsbase.h"
#include "noaccessnetworkaccessmanagerfactory.h"
#include "shell_integration.h"

#include "../logind.h"

#include <config-kscreenlocker.h>
#include <fcntl.h>
#include <iostream>
#include <kscreenlocker_greet_logging.h>
#include <signal.h>
#include <sys/prctl.h>
#include <unistd.h>

#include <LayerShellQt/Window>

// KDE
#include <KCrash>
#include <KLocalizedContext>
#include <KLocalizedQmlContext>
#include <KScreenDpms/Dpms>
#include <KWindowSystem>

#include <KUser>
// Plasma
#include <KPackage/Package>
#include <KPackage/PackageLoader>

#include <Plasma/Plasma>
#include <PlasmaQuick/PlasmaQuick>

// Qt
#include <QClipboard>
#include <QDBusConnection>
#include <QKeyEvent>
#include <QMimeData>
#include <QProcess>
#include <QProcessEnvironment>
#include <QTimer>
#include <QtEnvironmentVariables>
#include <qscreen.h>

#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlProperty>
#include <QQuickItem>
#include <QQuickView>

#include "pamauthenticator.h"
#include "pamauthenticators.h"

// this is usable to fake a "screensaver" installation for testing
// *must* be "0" for every public commit!
#define TEST_SCREENSAVER 0

static const QString s_plasmaShellService = QStringLiteral("org.kde.plasmashell");
static const QString s_osdServicePath = QStringLiteral("/org/kde/osdService");
static const QString s_osdServiceInterface = QStringLiteral("org.kde.osdService");

using namespace Qt::Literals;

namespace ScreenLocker
{
// disable DrKonqi as the crash dialog blocks the restart of the locker
void disableDrKonqi()
{
    KCrash::setDrKonqiEnabled(false);
}
// run immediately, before Q_CORE_STARTUP functions
// that would enable drkonqi
Q_CONSTRUCTOR_FUNCTION(disableDrKonqi)

// Verify that a package or its fallback is using the right API
bool verifyPackageApi(const KPackage::Package &package)
{
    if (package.metadata().value(QStringLiteral("X-Plasma-APIVersion"), QStringLiteral("1")).toInt() >= 2) {
        return true;
    }

    if (!package.filePath("lockscreenmainscript").contains(package.path())) {
        // The current package does not contain the lock screen and we are
        // using the fallback package. So check to see if that package has
        // the right version instead.
        if (package.fallbackPackage().metadata().value(QStringLiteral("X-Plasma-APIVersion"), QStringLiteral("1")).toInt() >= 2) {
            return true;
        }
    }

    return false;
}

LockscreenState *LockscreenState::create(QQmlEngine *, QJSEngine *)
{
    return new LockscreenState();
}

LockscreenState::LockscreenState(QObject *parent)
    : QObject(parent)
    , m_parentApp(nullptr)
{
}

void LockscreenState::init(UnlockApp *app)
{
    if (!m_parentApp) {
        m_parentApp = app;
    }
}

ActiveScreenMonitor::ActiveScreenMonitor(QObject *root)
    : QObject(root)
    , m_window(nullptr)
    , m_lockscreenState(nullptr)
    , m_active(false)
{
}

LockscreenState *ActiveScreenMonitor::lockscreenState()
{
    return m_lockscreenState;
}

void ActiveScreenMonitor::setLockscreenState(LockscreenState *lockscreen_state)
{
    if (m_lockscreenState) {
        disconnect(m_lockscreenState->m_parentApp, nullptr, this, nullptr);
    }
    m_lockscreenState = lockscreen_state;
    connect(m_lockscreenState->m_parentApp, &UnlockApp::viewEntered, this, &ActiveScreenMonitor::onScreenChange);
}

bool ActiveScreenMonitor::active() const
{
    return m_active;
}

void ActiveScreenMonitor::onScreenChange(QQuickView *view)
{
    Q_ASSERT(m_window);
    const auto newActive = (m_window == view);
    if (m_active != newActive) {
        m_active = newActive;
        Q_EMIT activeChanged();
    }
}

// App
UnlockApp::UnlockApp(int &argc, char **argv)
    : QGuiApplication(argc, argv)
    , m_delayedLockTimer(nullptr)
    , m_testing(false)
    , m_immediateLock(false)
    , m_graceTime(0)
    , m_noLock(false)
    , m_shellIntegration(new ShellIntegration(this))
    , m_logindIntegration(new LogindIntegration(this))
    , m_engine(PlasmaQuick::globalEngine())
{
    KLocalization::setupLocalizedContext(m_engine.get());

    m_authenticators = new PamAuthenticators(KUser().loginName(), this);

    auto state = m_engine->singletonInstance<LockscreenState *>("org.kde.kscreenlocker", "LockscreenState");
    state->init(this);

    initialize();
}

UnlockApp::~UnlockApp()
{
    if (m_wallpaperProcess && m_wallpaperProcess->state() != QProcess::NotRunning) {
        m_wallpaperProcess->terminate();
        if (!m_wallpaperProcess->waitForFinished(1000)) {
            m_wallpaperProcess->kill();
            m_wallpaperProcess->waitForFinished();
        }
    }
    closeWallpaperSocket();

    // workaround QTBUG-55460
    // will be fixed when themes port to QQC2
    for (auto view : std::as_const(m_views)) {
        if (QQuickItem *focusItem = view->activeFocusItem()) {
            focusItem->setFocus(false);
        }
    }
    qDeleteAll(m_views);
}

void UnlockApp::initialize()
{
    KScreenSaverSettingsBase::self()->load();

    setShell(m_shellIntegration->defaultShell());

    const KUser user;
    const QString fullName = user.property(KUser::FullName).toString();

    m_userName = fullName.isEmpty() ? user.loginName() : fullName;
    m_userImage = user.faceIconPath();

    installEventFilter(this);

    QDBusConnection::sessionBus().connect(s_plasmaShellService,
                                          s_osdServicePath,
                                          s_osdServiceInterface,
                                          QStringLiteral("osdProgress"),
                                          this,
                                          SLOT(osdProgress(QString, int, int, QString)));
    QDBusConnection::sessionBus()
        .connect(s_plasmaShellService, s_osdServicePath, s_osdServiceInterface, QStringLiteral("osdText"), this, SLOT(osdText(QString, QString)));
}

static void setCloseOnExec(int fd, bool enabled)
{
    if (fd < 0) {
        return;
    }

    const int flags = fcntl(fd, F_GETFD);
    if (flags >= 0) {
        const int updatedFlags = enabled ? flags | FD_CLOEXEC : flags & ~FD_CLOEXEC;
        if (updatedFlags != flags) {
            fcntl(fd, F_SETFD, updatedFlags);
        }
    }
}

void UnlockApp::launchWallpaper()
{
    m_wallpaperProcess = new QProcess(this);
    auto environment = QProcessEnvironment::systemEnvironment();

    const int greeterSocket = static_cast<int>(qEnvironmentVariableIntegerValue("WAYLAND_SOCKET").value_or(-1));
    const int wallpaperSocket = static_cast<int>(qEnvironmentVariableIntegerValue(WALLPAPER_WAYLAND_SOCKET_ENV).value_or(-1));
    // Don't leak them into the wallpaper process.
    setCloseOnExec(greeterSocket, true);
    setCloseOnExec(wallpaperSocket, true);
    environment.remove(QStringLiteral(WALLPAPER_WAYLAND_SOCKET_ENV));

    if (wallpaperSocket > -1) {
        environment.insert(QStringLiteral("WAYLAND_SOCKET"), QString::number(wallpaperSocket));
        m_wallpaperSocketFd = wallpaperSocket;
    } else {
        environment.remove(QStringLiteral("WAYLAND_SOCKET"));
    }

    const pid_t parentPid = getpid();
    m_wallpaperProcess->setChildProcessModifier([wallpaperSocket, parentPid] {
        // Terminate plasma-wallpaper if the greeter crashes.
        if (prctl(PR_SET_PDEATHSIG, SIGTERM) != 0 || getppid() != parentPid) {
            _exit(127);
        }
        setCloseOnExec(wallpaperSocket, false);
    });

    m_wallpaperProcess->setProcessEnvironment(environment);
    connect(m_wallpaperProcess, &QProcess::started, this, &UnlockApp::closeWallpaperSocket);
    connect(m_wallpaperProcess, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) {
            qCWarning(KSCREENLOCKER_GREET) << "Failed to start plasma-wallpaper:" << m_wallpaperProcess->errorString();
            closeWallpaperSocket();
        }
    });
    m_wallpaperProcess->start(QStringLiteral(PLASMA_WALLPAPER_BIN),
                              {QStringLiteral("-c"),
                               QStringLiteral("kscreenlockerrc"), //
                               QStringLiteral("--layer"),
                               QStringLiteral("top"), //
                               QStringLiteral("--force-image-animation"), //
                               QStringLiteral("--no-dbus")});
}

void UnlockApp::closeWallpaperSocket()
{
    if (m_wallpaperSocketFd > -1) {
        close(m_wallpaperSocketFd);
        m_wallpaperSocketFd = -1;
    }
}

QWindow *UnlockApp::getActiveScreen()
{
    QWindow *activeScreen = nullptr;

    if (m_views.isEmpty()) {
        return activeScreen;
    }

    for (QQuickView *view : std::as_const(m_views)) {
        if (view->geometry().contains(QCursor::pos())) {
            activeScreen = view;
            break;
        }
    }
    if (!activeScreen) {
        activeScreen = m_views.first();
    }

    return activeScreen;
}

void UnlockApp::initialViewSetup()
{
    for (QScreen *screen : screens()) {
        handleScreen(screen);
    }
    connect(this, &UnlockApp::screenAdded, this, &UnlockApp::handleScreen);
}

void UnlockApp::handleScreen(QScreen *screen)
{
    if (screen->geometry().isNull()) {
        return;
    }
    auto *view = createViewForScreen(screen);
    m_views << view;
    connect(this, &QGuiApplication::screenRemoved, view, [this, view, screen](QScreen *removedScreen) {
        if (removedScreen != screen) {
            return;
        }
        m_views.removeOne(view);
        delete view;
    });
}

QQuickView *UnlockApp::createViewForScreen(QScreen *screen)
{
    // create the view
    auto *view = new QQuickView(m_engine.get(), nullptr);

    view->setColor(Qt::transparent);
    view->setScreen(screen);
    view->setGeometry(screen->geometry());

    connect(screen, &QScreen::geometryChanged, view, [view](const QRect &geo) {
        view->setGeometry(geo);
    });

    auto oldFactory = view->engine()->networkAccessManagerFactory();
    view->engine()->setNetworkAccessManagerFactory(nullptr);
    delete oldFactory;
    view->engine()->setNetworkAccessManagerFactory(new NoAccessNetworkAccessManagerFactory);

    if (!m_testing) {
        view->setFlags(Qt::FramelessWindowHint);
    }

    // engine stuff
    QQmlContext *context = view->engine()->rootContext();
    connect(view->engine(), &QQmlEngine::quit, this, [this]() {
        qCDebug(KSCREENLOCKER_GREET) << "Greeter quit signal received, checking if we are unlocked";
        if (m_authenticators->isUnlocked()) {
            qCDebug(KSCREENLOCKER_GREET) << "Unlocked";
            // Mind that we can quit properly. All the blocking PAM tech is in subprocesses that will get reaped either
            // by destructors or by themselves once they notice we are gone.
            qApp->quit();
        } else {
            qCWarning(KSCREENLOCKER_GREET) << "Greeter tried to quit without being unlocked";
        }
    });

    context->setContextProperty(QStringLiteral("kscreenlocker_userName"), m_userName);
    context->setContextProperty(QStringLiteral("kscreenlocker_userImage"), m_userImage);
    context->setContextProperty(QStringLiteral("authenticator"), m_authenticators);
    context->setContextProperty(QStringLiteral("config"), m_shellIntegration->configuration());

    view->setSource(m_mainQmlPath);
    // on error, load the fallback lockscreen to not lock the user out of the system
    if (view->status() != QQuickView::Ready) {
        static const QUrl fallbackUrl(QUrl(QStringLiteral("qrc:/fallbacktheme/LockScreen.qml")));

        qCWarning(KSCREENLOCKER_GREET) << "Failed to load lockscreen QML, falling back to built-in locker";
        for (const auto &error : view->errors()) {
            qCWarning(KSCREENLOCKER_GREET) << error;
        }

        m_mainQmlPath = fallbackUrl;
        view->setSource(fallbackUrl);

        if (view->status() != QQuickView::Ready) {
            qCWarning(KSCREENLOCKER_GREET) << "Failed to load the fallback lockscreen QML, something went really wrong! Terminating...";
            for (const auto &error : view->errors()) {
                qCWarning(KSCREENLOCKER_GREET) << error;
            }
            std::terminate();
        }
    }
    view->setResizeMode(QQuickView::SizeRootObjectToView);

    QQmlProperty lockProperty(view->rootObject(), QStringLiteral("locked"));
    lockProperty.write(m_immediateLock || (!m_noLock && !m_delayedLockTimer));

    // verify that the engine's controller didn't change
    Q_ASSERT(dynamic_cast<NoAccessNetworkAccessManagerFactory *>(view->engine()->networkAccessManagerFactory()));

    if (KWindowSystem::isPlatformWayland()) {
        if (auto layerShellWindow = LayerShellQt::Window::get(view)) {
            layerShellWindow->setExclusiveZone(-1);
            layerShellWindow->setLayer(LayerShellQt::Window::LayerTop);
            layerShellWindow->setKeyboardInteractivity(LayerShellQt::Window::KeyboardInteractivityExclusive);
            layerShellWindow->setScreen(screen);
        }
    }

    // showFullScreen is implicit on X11 (through geometry and hints) and Wayland (layer-shell)
    view->show();
    view->raise();

    auto onFrameSwapped = [this, view] {
        markViewsAsVisible(view->rootObject());
    };
    connect(view, &QQuickWindow::frameSwapped, view, onFrameSwapped, static_cast<Qt::ConnectionType>(Qt::QueuedConnection | Qt::SingleShotConnection));

    return view;
}

void UnlockApp::markViewsAsVisible(QQuickItem *view)
{
    QQmlProperty showProperty(view, QStringLiteral("viewVisible"));
    showProperty.write(true);
    // random state update, actually rather required on init only
    QMetaObject::invokeMethod(this, "getFocus", Qt::QueuedConnection);

    auto mime1 = new QMimeData;
    // Effectively we want to clear the clipboard
    // however some clipboard managers (like klipper with it's default settings)
    // will prevent an empty clipboard
    // we need some non-empty non-text mimeData to replace the clipboard so we don't leak real data to a user pasting into the text field
    // as the clipboard is cleared on close, klipper will then put the original text back when we exit
    mime1->setData(QStringLiteral("x-kde-lockscreen"), QByteArrayLiteral("empty"));
    // ownership is transferred
    QGuiApplication::clipboard()->setMimeData(mime1, QClipboard::Clipboard);

    auto mime2 = new QMimeData;
    mime2->setData(QStringLiteral("x-kde-lockscreen"), QByteArrayLiteral("empty"));
    QGuiApplication::clipboard()->setMimeData(mime2, QClipboard::Selection);
}

void UnlockApp::getFocus()
{
    QWindow *activeScreen = getActiveScreen();

    if (!activeScreen) {
        return;
    }
    // this loop is required to make the qml/graphicsscene properly handle the shared keyboard input
    // ie. "type something into the box of every greeter"
    for (QQuickView *view : std::as_const(m_views)) {
        if (!m_testing) {
            view->setKeyboardGrabEnabled(true); // TODO - check whether this still works in master!
        }
    }
    // activate window and grab input to be sure it really ends up there.
    // focus setting is still required for proper internal QWidget state (and eg. visual reflection)
    if (!m_testing) {
        activeScreen->setKeyboardGrabEnabled(true); // TODO - check whether this still works in master!
    }
    activeScreen->requestActivate();
}

void UnlockApp::graceLockEnded()
{
    m_authenticators->setGraceLocked(false);

    delete m_delayedLockTimer;
    m_delayedLockTimer = nullptr;

    for (QQuickView *view : std::as_const(m_views)) {
        QQmlProperty lockProperty(view->rootObject(), QStringLiteral("locked"));
        lockProperty.write(true);
    }
}

void UnlockApp::setTesting(bool enable)
{
    qCDebug(KSCREENLOCKER_GREET) << "Testing mode enabled:" << enable;

    m_testing = enable;
    if (m_views.isEmpty()) {
        return;
    }
    if (enable) {
        // remove bypass window manager hint
        for (QQuickView *view : std::as_const(m_views)) {
            view->setFlags(view->flags() & ~Qt::X11BypassWindowManagerHint);
        }
    } else {
        for (QQuickView *view : std::as_const(m_views)) {
            view->setFlags(view->flags() | Qt::X11BypassWindowManagerHint);
        }
    }
}

void UnlockApp::setShell(const QString &shell)
{
    m_packageName = shell;
    KPackage::Package package = KPackage::PackageLoader::self()->loadPackage(QStringLiteral("Plasma/Shell"));

    if (!m_packageName.isEmpty()) {
        package.setPath(m_packageName);
    }

    if (!verifyPackageApi(package)) {
        qCWarning(KSCREENLOCKER_GREET) << "Lockscreen QML outdated, falling back to default";
        package.setPath(QStringLiteral("org.kde.plasma.desktop"));
    }

    m_mainQmlPath = package.fileUrl("lockscreenmainscript");

    m_shellIntegration->setPackage(package);
    m_shellIntegration->setConfig(KScreenSaverSettingsBase::self()->sharedConfig());
    m_shellIntegration->init();
}

void UnlockApp::setImmediateLock(bool immediate)
{
    m_immediateLock = immediate;
}

void UnlockApp::lockImmediately()
{
    setImmediateLock(true);
    graceLockEnded();
}

bool UnlockApp::eventFilter(QObject *obj, QEvent *event)
{
    if (event->type() == QEvent::Enter) {
        if (m_views.contains(obj)) {
            Q_EMIT viewEntered(qobject_cast<QQuickView *>(obj));
        }
        return false;
    } else if (event->type() == QEvent::KeyPress) { // react if saver is visible
        return false; // we don't care
    } else if (event->type() == QEvent::KeyRelease) { // conditionally reshow the saver
        QKeyEvent *ke = static_cast<QKeyEvent *>(event);
        if (ke->key() != Qt::Key_Escape) {
            return false; // irrelevant
        } else if (!m_testing) { // don't turn screen off in testing mode.
            auto dpms = new KScreen::Dpms(this);
            if (dpms->isSupported()) {
                connect(dpms, &KScreen::Dpms::hasPendingChangesChanged, this, [dpms](bool hasPendingChanges) {
                    if (!hasPendingChanges) {
                        dpms->deleteLater();
                    }
                });
                dpms->switchMode(KScreen::Dpms::Off);
            } else {
                dpms->deleteLater();
            }
        }
        return true; // don't pass
    }

    return false;
}

void UnlockApp::setGraceTime(int milliseconds)
{
    m_graceTime = milliseconds;
    if (milliseconds < 0 || m_delayedLockTimer || m_noLock || m_immediateLock) {
        return;
    }
    m_authenticators->setGraceLocked(true);
    m_delayedLockTimer = new QTimer(this);
    m_delayedLockTimer->setSingleShot(true);
    connect(m_delayedLockTimer, &QTimer::timeout, this, &UnlockApp::graceLockEnded);
    m_delayedLockTimer->start(m_graceTime);
}

void UnlockApp::setNoLock(bool noLock)
{
    m_noLock = noLock;
}

void UnlockApp::osdProgress(const QString &icon, int percent, int maximumPercent, const QString &additionalText)
{
    for (auto v : std::as_const(m_views)) {
        auto osd = v->rootObject()->findChild<QQuickItem *>(QStringLiteral("onScreenDisplay"));
        if (!osd) {
            continue;
        }
        // Update max value first to prevent value from being clamped
        osd->setProperty("osdMaxValue", maximumPercent);
        osd->setProperty("osdValue", percent);
        osd->setProperty("osdAdditionalText", additionalText);
        osd->setProperty("showingProgress", true);
        osd->setProperty("icon", icon);
        QMetaObject::invokeMethod(osd, "show");
    }
}

void UnlockApp::osdText(const QString &icon, const QString &additionalText)
{
    for (auto v : std::as_const(m_views)) {
        auto osd = v->rootObject()->findChild<QQuickItem *>(QStringLiteral("onScreenDisplay"));
        if (!osd) {
            continue;
        }
        osd->setProperty("showingProgress", false);
        osd->setProperty("osdValue", additionalText);
        osd->setProperty("icon", icon);
        QMetaObject::invokeMethod(osd, "show");
    }
}

} // namespace
