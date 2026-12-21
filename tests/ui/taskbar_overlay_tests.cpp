// TB1 unit tests, non-Windows rules (UI_BATCH_PLAN.md §2.3): everything is a no-op.
// supported() is false, attachWindow/setKind/setDescription store nothing observable,
// detaching and re-attaching do not crash, and the tray-icon mapping itself is covered by
// the shared shell_logic tests. The COM half (ITaskbarList3::SetOverlayIcon, HWND
// recreation, Explorer restart) is MinGW -fsyntax-only checked here and PC3-verified.
// An injectable acquire hook covers the no-cache and failed-HRESULT paths on every CI OS.
#include "shell/taskbar_overlay.h"

#ifdef Q_OS_WIN
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <QAbstractEventDispatcher>
#include <QByteArray>
#endif

#include <QCoreApplication>
#include <QEvent>
#include <QGuiApplication>
#include <QPlatformSurfaceEvent>
#include <QWindow>
#include <cstdio>

using namespace subrec::shell;

namespace {

int g_failures = 0;

void check(bool ok, const char *what)
{
    if (!ok) {
        ++g_failures;
        std::fprintf(stderr, "FAIL: %s\n", what);
    }
}

struct SessionCounters {
    int acquire = 0;
    int setOverlay = 0;
    int release = 0;
    int hr = 0;
};

SessionCounters g_session;

class SurfaceCounter final : public QObject {
public:
    int created = 0;
    int aboutToDestroy = 0;
    bool handleWasNonNullDuringDestroy = false;

    bool eventFilter(QObject *watched, QEvent *event) override
    {
        if (event->type() != QEvent::PlatformSurface)
            return QObject::eventFilter(watched, event);
        auto *window = qobject_cast<QWindow *>(watched);
        const auto surface = static_cast<QPlatformSurfaceEvent *>(event);
        if (!window || !surface)
            return QObject::eventFilter(watched, event);
        if (surface->surfaceEventType() == QPlatformSurfaceEvent::SurfaceCreated) {
            ++created;
        } else if (surface->surfaceEventType() == QPlatformSurfaceEvent::SurfaceAboutToBeDestroyed) {
            ++aboutToDestroy;
            handleWasNonNullDuringDestroy = window->handle() != nullptr;
        }
        return QObject::eventFilter(watched, event);
    }
};

void dumpCounts(const char *step)
{
    std::fprintf(stderr, "COUNTS %s: acquire=%d setOverlay=%d release=%d\n",
                 step, g_session.acquire, g_session.setOverlay, g_session.release);
}

// Same condition (actual == expected) and the same expected values as before;
// on failure also print both numbers and the three running counters.
void checkEq(int actual, int expected, const char *what)
{
    check(actual == expected, what);
    if (actual != expected) {
        std::fprintf(stderr,
                     "  actual=%d expected=%d (acquire=%d setOverlay=%d release=%d)\n",
                     actual, expected, g_session.acquire, g_session.setOverlay,
                     g_session.release);
    }
}

TaskbarOverlay::Session testAcquire()
{
    ++g_session.acquire;
    TaskbarOverlay::Session session;
    session.handle = &g_session;
    session.setOverlayIcon = [](void *handle, quintptr, void *, const void *) -> int {
        auto *counters = static_cast<SessionCounters *>(handle);
        ++counters->setOverlay;
        return counters->hr;
    };
    session.release = [](void *handle) {
        ++static_cast<SessionCounters *>(handle)->release;
    };
    return session;
}

} // namespace

int main(int argc, char **argv)
{
    QGuiApplication app(argc, argv); // QWindow needs a GUI application instance

#ifndef Q_OS_WIN
    check(!TaskbarOverlay::supported(), "supported() is false off Windows");
#else
    check(TaskbarOverlay::supported(), "supported() is true on Windows");
#endif

    {
        TaskbarOverlay overlay;
        QWindow window; // no native surface needed: off Windows attach only stores it

        overlay.setKind(TrayIconKind::Recording);
        overlay.setDescription(QStringLiteral("录制中"));
        overlay.attachWindow(&window);

        // All five states + Idle clear, with re-attach in between; none of this may
        // crash or assert regardless of platform.
        for (const TrayIconKind kind : {TrayIconKind::Idle, TrayIconKind::Transition,
                                        TrayIconKind::Recording, TrayIconKind::Paused,
                                        TrayIconKind::Error}) {
            overlay.setKind(kind);
            check(true, "setKind accepts the state");
        }
        overlay.setDescription(QString());
        overlay.attachWindow(nullptr);
        overlay.attachWindow(&window);
        overlay.setKind(TrayIconKind::Recording);
    }
    check(true, "destroy with an attached window is clean");

    {
        TaskbarOverlay overlay;
        auto *window = new QWindow;
        overlay.attachWindow(window);
        delete window;
        overlay.setKind(TrayIconKind::Error);
        overlay.attachWindow(nullptr);
        check(true, "destroyed attached window is cleared safely");
    }

    {
        TaskbarOverlay overlay;
        auto *window = new QWindow;
        SurfaceCounter surfaces;
        window->installEventFilter(&surfaces);
        window->create();
        check(window->handle() != nullptr, "real QWindow create provides a platform handle");
        const int createdBeforeDestroy = surfaces.created;
        overlay.attachWindow(window);
        window->destroy();
        check(surfaces.aboutToDestroy == 1, "destroy emits one SurfaceAboutToBeDestroyed event");
        check(surfaces.handleWasNonNullDuringDestroy,
              "QWindow::handle() is non-null during SurfaceAboutToBeDestroyed");
        check(window->handle() == nullptr, "QWindow::handle() stays null after destroy");
        checkEq(surfaces.created, createdBeforeDestroy,
                "destroy does not recreate a platform surface");
#ifdef Q_OS_WIN
        auto *dispatcher = QAbstractEventDispatcher::instance();
        check(dispatcher != nullptr, "a native event dispatcher is available");
        if (dispatcher) {
            MSG message{};
            message.hwnd = nullptr;
            qintptr result = 0;

            message.message = WM_DPICHANGED;
            (void)dispatcher->filterNativeEvent(QByteArrayLiteral("windows_generic_MSG"),
                                                &message, &result);
            check(window->handle() == nullptr,
                  "WM_DPICHANGED does not recreate a destroyed window");
            checkEq(surfaces.created, createdBeforeDestroy,
                    "WM_DPICHANGED does not recreate a platform surface after destroy");

            message.hwnd = nullptr;
            message.message = RegisterWindowMessageW(L"TaskbarButtonCreated");
            (void)dispatcher->filterNativeEvent(QByteArrayLiteral("windows_generic_MSG"),
                                                &message, &result);
            check(window->handle() == nullptr,
                  "TaskbarButtonCreated does not recreate a destroyed window");
            checkEq(surfaces.created, createdBeforeDestroy,
                    "TaskbarButtonCreated does not recreate a platform surface after destroy");
        }
#endif
        delete window;
        checkEq(surfaces.created, createdBeforeDestroy,
                "delete does not recreate a platform surface");
    }

#ifdef Q_OS_WIN
    {
        g_session = SessionCounters{};
        TaskbarOverlay overlay;
        overlay.setTestAcquire(&testAcquire);
        QWindow window;
        overlay.attachWindow(&window);
        const int acquired = g_session.acquire;

        QPlatformSurfaceEvent aboutToDestroy(QPlatformSurfaceEvent::SurfaceAboutToBeDestroyed);
        QCoreApplication::sendEvent(&window, &aboutToDestroy);
        checkEq(g_session.acquire, acquired,
                "SurfaceAboutToBeDestroyed does not reacquire the taskbar session");

        QEvent winIdChange(QEvent::WinIdChange);
        QCoreApplication::sendEvent(&window, &winIdChange);
        checkEq(g_session.acquire, acquired,
                "WinIdChange without a native handle does not force window creation");
    }
#endif

    // Injected factory (per-instance): every apply must acquire and release; a failed
    // SetOverlayIcon must still release and a later apply must still run (would fail
    // if the pointer were cached or a failure path skipped release). The hook is set
    // on the overlay itself so apply() cannot miss it (928d794 Windows CI: all 12
    // counters stayed 0 with a process-wide file-static hook).
    {
        g_session = SessionCounters{};

        TaskbarOverlay overlay;
        overlay.setTestAcquire(&testAcquire);
        QWindow window;
        dumpCounts("before attach");
        overlay.attachWindow(&window);
        dumpCounts("after attach");
        checkEq(g_session.acquire, 1, "attach acquires a session");
        checkEq(g_session.setOverlay, 1, "attach calls SetOverlayIcon");
        checkEq(g_session.release, 1, "attach releases the session (no cache)");

        overlay.setKind(TrayIconKind::Recording);
        dumpCounts("after setKind Recording");
        checkEq(g_session.acquire, 2, "setKind acquires a new session");
        checkEq(g_session.setOverlay, 2, "setKind calls SetOverlayIcon on the new session");
        checkEq(g_session.release, 2, "setKind releases after apply (no cache)");

        g_session.hr = static_cast<int>(0x80004005); // E_FAIL
        overlay.setKind(TrayIconKind::Idle);
        dumpCounts("after setKind Idle (E_FAIL)");
        checkEq(g_session.acquire, 3, "failed apply still acquires");
        checkEq(g_session.setOverlay, 3, "failed apply still calls SetOverlayIcon");
        checkEq(g_session.release, 3, "failed SetOverlayIcon still releases");

        g_session.hr = 0;
        overlay.setKind(TrayIconKind::Recording);
        dumpCounts("after setKind Recording (retry)");
        checkEq(g_session.acquire, 4, "apply after a failure acquires again");
        checkEq(g_session.setOverlay, 4, "apply after a failure calls SetOverlayIcon again");
        checkEq(g_session.release, 4, "apply after a failure still releases");
    }

    if (g_failures == 0) std::printf("taskbar_overlay_tests: all checks passed\n");
    return g_failures == 0 ? 0 : 1;
}
