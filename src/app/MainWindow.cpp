#include "app/CommandPalette.h"
#include "app/MainWindow.h"

#include "app/About.h"
#include "app/ActivityBar.h"
#include "app/Addresses.h"
#include "app/ConnectionDialog.h"
#include "app/ElidingDelegate.h"
#include "app/Icons.h"
#include "app/Imports.h"
#include "app/KrdcImport.h"
#include "app/Reachability.h"
#include "app/LockKeys.h"
#include "app/Look.h"
#include "app/MonitorWindow.h"
#include "app/AzureGuest.h"
#include "app/AzureSerial.h"
#include "app/AzureView.h"
#include "app/HyperVView.h"
#include "app/PanelTree.h"
#include "app/ProxmoxSettings.h"
#include "app/ProxmoxView.h"
#include "app/ProxmoxNode.h"
#include "app/ProxmoxClient.h"
#include "app/Keymap.h"
#ifdef PORTAL_MUX_LIBVIRT
#include "app/KvmGuest.h"
#include "app/KvmHost.h"
#include "app/LibvirtVms.h"
#include "app/VmView.h"
#endif
#include "app/VmConsole.h"
#include "app/RemoteView.h"
#include "app/PageRail.h"
#include "app/SessionTabs.h"
#include "app/Prompts.h"
#include "app/Snippets.h"
#include "app/SshKeys.h"
#include "app/SplitView.h"
#include "app/SftpView.h"
#include "app/Logins.h"
#include "app/SshServers.h"
#include "app/WindowEffects.h"
#include "core/Properties.h"
#include "core/TestPatternSession.h"
#include "android/ScrcpySession.h"
#include "moonlight/MoonlightSession.h"
#include "rdp/RdpSession.h"
#include "spice/SpiceDisplaySession.h"
#include "ssh/SshConfig.h"
#include "ssh/SshTerminalSession.h"
#include "ssh/SshTunnel.h"
#include "local/LocalTerminalSession.h"
#include "stream/StreamTerminalSession.h"
#include "terminal/ColorSchemes.h"
#include "terminal/TerminalView.h"
#include "vnc/VncSession.h"

#include <QActionGroup>
#include <QApplication>
#include <QClipboard>
#include <QCollator>
#include <QCloseEvent>
#include <QComboBox>
#include <QCheckBox>
#include <QDesktopServices>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFontDatabase>
#include <QFormLayout>
#include <QGridLayout>
#include <QGroupBox>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenuBar>
#include <QMessageBox>
#include <QPainter>
#include <QPointer>
#include <QProcess>
#include <QProgressBar>
#include <QProgressDialog>
#include <QPushButton>
#include <QRadioButton>
#include <QSaveFile>
#include <QScopedValueRollback>
#include <QScrollArea>
#include <QSettings>
#include <QSlider>
#include <QSplitter>
#include <QSignalBlocker>
#include <QStackedWidget>
#include <QStyledItemDelegate>
#include <QStandardPaths>
#include <QStatusBar>
#include <QStyleHints>
#include <QTabBar>
#include <QTcpSocket>
#include <QUuid>
#include <QToolBar>
#include <QToolButton>
#include <QWidgetAction>
#include <QTimer>
#include <QTreeWidget>
#include <QTreeWidgetItemIterator>
#include <QUdpSocket>
#include <QUrl>
#include <QVBoxLayout>
#include <QWindow>

#include <algorithm>
#include <chrono>
#include <functional>
#include <set>
#include <map>
#include <memory>
#include <tuple>

using rdc::Connection;
using rdc::Protocol;
using rdc::SessionState;

static constexpr int IdRole = Qt::UserRole;
static constexpr int ReadOnlyRole = Qt::UserRole + 1;
static constexpr int WindowRole = Qt::UserRole + 2; // Sessions: a detached window
static constexpr int FoldRole = Qt::UserRole + 3;   // a group's id for its folding
static constexpr int AlwaysRole = Qt::UserRole + 4; // Settings → Sidebar: a view that can't be hidden

namespace {
class AlwaysOnDelegate : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;

protected:
    void initStyleOption(QStyleOptionViewItem* option, const QModelIndex& index) const override
    {
        QStyledItemDelegate::initStyleOption(option, index);
        if (!index.data(AlwaysRole).toBool()) return;
        option->state &= ~QStyle::State_Enabled; // greyed, as a disabled menu item: the check too
        option->palette.setCurrentColorGroup(QPalette::Disabled);
    }
};
} // namespace

static std::vector<std::string> secretKeys(rdc::Protocol protocol)
{
    using rdc::Protocol;
    std::vector<std::string> keys;
    if (protocol == Protocol::RDP || protocol == Protocol::VNC || protocol == Protocol::SPICE || protocol == Protocol::SSH)
        keys.push_back(""); // the others have no password field
    for (const rdc::PropertyDef& d : rdc::properties(protocol))
        if (d.kind == rdc::PropertyKind::Secret) keys.push_back(d.key);
    return keys;
}

// Settings → Layout → Appearance; as the system unless chosen
static void applyColorScheme(const QSettings* settings)
{
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
    const QString chosen = settings->value(QStringLiteral("appearance/colorScheme")).toString();
    QGuiApplication::styleHints()->setColorScheme(chosen == QLatin1String("light")  ? Qt::ColorScheme::Light
                                                  : chosen == QLatin1String("dark") ? Qt::ColorScheme::Dark
                                                                                    : Qt::ColorScheme::Unknown);
#else
    Q_UNUSED(settings)
#endif
}

// its saved SSH servers too: the tunnel's password, the jump host's address, key and password
static void readSecrets(QObject* context, QSettings* settings, Connection c, std::function<void(Connection)> done)
{
    struct State {
        Connection c;
        std::vector<std::pair<std::string, std::string>> sources; // secret's name, option ("": the password)
        size_t next = 0;
        std::function<void(Connection)> done;
        std::function<void()> step;
    };
    auto state = std::make_shared<State>();
    std::string loginPassword;
    c = withDefaults(settings, std::move(c), &loginPassword);
    for (const std::string& key : secretKeys(c.protocol))
        state->sources.emplace_back(key.empty() && !loginPassword.empty() ? loginPassword : connectionSecret(c.id, key), key);
    if (const auto via = findSshServer(settings, QString::fromStdString(c.option("tunnel"))); via && via->auth == QLatin1String("password"))
        state->sources.emplace_back(sshServerSecret(via->id), "tunnel.password");
    if (const auto jump = findSshServer(settings, QString::fromStdString(c.option("jumpHost")))) {
        c.options["jumpHost"] = jump->address().toStdString();
        if (jump->auth == QLatin1String("publicKey")) c.options["jumpHost.keyFile"] = jump->keyFile.toStdString();
        else state->sources.emplace_back(sshServerSecret(jump->id), "jumpHost.password");
    }
    state->c = std::move(c);
    state->done = std::move(done);
    state->step = [context, weak = std::weak_ptr<State>(state)] { // weak: no self-reference cycle
        const auto s = weak.lock();
        if (s->next == s->sources.size()) return s->done(s->c);
        const auto [name, key] = s->sources[s->next++];
        secrets::read(name, context, [s, key](QString value) {
            if (!value.isEmpty()) // nothing stored: keep libvirt's display password
                (key.empty() ? s->c.password : s->c.options[key]) = value.toStdString();
            s->step();
        });
    };
    state->step();
}

// what was typed at a prompt, so Reconnect doesn't ask again
static Connection withTyped(Connection c, const rdc::Credentials& typed)
{
    if (!typed.password.empty()) c.password = typed.password;
    if (!typed.username.empty()) c.username = typed.username;
    if (!typed.domain.empty() && rdc::findProperty(c.protocol, "domain")) c.options["domain"] = typed.domain;
    return c;
}

static QString protocolLabel(Protocol p)
{
    switch (p) {
    case Protocol::RDP: return QStringLiteral("RDP");
    case Protocol::VNC: return QStringLiteral("VNC");
    case Protocol::SPICE: return QStringLiteral("SPICE");
    case Protocol::SSH: return QStringLiteral("SSH");
    case Protocol::Android: return QStringLiteral("Android");
    case Protocol::Moonlight: return QStringLiteral("Moonlight");
    case Protocol::Local: return QStringLiteral("Terminal");
    case Protocol::Telnet: return QStringLiteral("Telnet");
    case Protocol::Serial: return QStringLiteral("Serial");
    case Protocol::Container: return QStringLiteral("Container");
    }
    return {};
}

static QIcon protocolIcon(const QString& label)
{
    static const std::pair<const char*, const char*> glyphs[] = {
        {"RDP", "grid-2x2"}, {"VNC", "monitor"}, {"SPICE", "monitor-cog"}, {"SSH", "square-terminal"},
        {"SFTP", "folders"}, {"Android", "smartphone"}, {"Moonlight", "gamepad-2"}, {"Terminal", "terminal"}, {"Test", "image"},
        {"Telnet", "network"}, {"Serial", "usb"}, {"Container", "box"}, {"KVM", "monitor-cog"}};
    if (label == QLatin1String("Proxmox")) return icons::brand("proxmox-line");
    if (label == QLatin1String("Azure")) return icons::brand("azure-line");
    for (auto [name, glyph] : glyphs)
        if (label == QLatin1String(name)) return icons::lucide(glyph);
    return {};
}

static QWidget* viewPage(const QString& title, QWidget* body, const QList<QAction*>& actions)
{
    auto* label = new QLabel(title.toUpper());
    QFont font; // family follows the window font
    font.setBold(true);
    font.setPointSizeF(QApplication::font().pointSizeF() * 0.85);
    label->setFont(font);
    label->setMinimumHeight(26);
    label->setContentsMargins(10, 2, 2, 2);
    auto* page = new QWidget;
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    layout->addWidget(label);
    if (!actions.isEmpty()) { // under the title, which a narrow sidebar then shows whole
        auto* bar = new QHBoxLayout;
        bar->setContentsMargins(6, 0, 2, 4); // the icons start under the title's first letter
        bar->setSpacing(0);
        bool stretched = false;
        for (QAction* action : actions) {
            if (!action) { // what follows goes to the right end
                bar->addStretch();
                stretched = true;
                continue;
            }
            auto* button = new QToolButton;
            button->setDefaultAction(action);
            button->setAutoRaise(true);
            button->setIconSize(QSize(16, 16));
            if (action->menu()) button->setPopupMode(QToolButton::InstantPopup);
            bar->addWidget(button);
        }
        if (!stretched) bar->addStretch();
        layout->addLayout(bar);
    }
    layout->addWidget(body, 1);
    return page;
}

static QProcessEnvironment commandEnvironment(const Connection& c)
{
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("PORTAL_MUX_NAME"), QString::fromStdString(c.name));
    env.insert(QStringLiteral("PORTAL_MUX_HOST"), QString::fromStdString(c.host));
    env.insert(QStringLiteral("PORTAL_MUX_PORT"), QString::number(c.effectivePort()));
    env.insert(QStringLiteral("PORTAL_MUX_USER"), QString::fromStdString(c.username));
    return env;
}

static void setShellCommand(QProcess& process, const QString& command)
{
#ifdef Q_OS_WIN
    process.setProgram(QStringLiteral("cmd.exe"));
    process.setNativeArguments(QStringLiteral("/c ") + command);
#else
    process.setProgram(QStringLiteral("/bin/sh"));
    process.setArguments({QStringLiteral("-c"), command});
#endif
}

// A session in its own window; closing it puts the tab back
class DetachedWindow : public QMainWindow {
public:
    DetachedWindow(QWidget* parent, std::function<void(DetachedWindow*)> reattach)
        : QMainWindow(parent, Qt::Window), reattach_(std::move(reattach))
    {
    }
    QWidget* page() const { return centralWidget(); }
    QString title, toolTip;
    QToolBar* bar = nullptr;
    QAction* attach = nullptr;

protected:
    void closeEvent(QCloseEvent* event) override
    {
        if (!page()) return QMainWindow::closeEvent(event);
        event->ignore();
        reattach_(this);
    }

private:
    std::function<void(DetachedWindow*)> reattach_;
};

// set before focusWindowChanged, unlike activeWindow()
static DetachedWindow* activeDetached()
{
    for (QWindow* w = QGuiApplication::focusWindow(); w; w = w->transientParent()) // menu → detached → main window
        for (QWidget* top : QApplication::topLevelWidgets())
            if (auto* d = dynamic_cast<DetachedWindow*>(top); d && d->windowHandle() == w) return d;
    return nullptr;
}

static QWidget* sessionOf(QWidget* page) // what holds the session's properties: a Proxmox guest tab's shown console
{
    if (auto* guest = qobject_cast<GuestTab*>(page)) return guest->shownConsole();
    return page;
}

static RemoteView* viewOf(QWidget* page)
{
    QWidget* session = sessionOf(page);
    return session ? session->findChild<RemoteView*>() : nullptr;
}

static TerminalView* terminalOf(QWidget* page) // the page, the split's current one, or the terminal in it
{
    page = sessionOf(page);
    if (auto* split = qobject_cast<SplitView*>(page)) page = split->current();
    if (auto* terminal = qobject_cast<TerminalView*>(page)) return terminal;
    return page ? page->findChild<TerminalView*>() : nullptr;
}

static QString protocolOf(QWidget* page)
{
    const QWidget* session = sessionOf(page);
    return session ? session->property("protocol").toString() : QString();
}

static SplitView* splitOf(const QWidget* widget)
{
    for (QWidget* w = widget ? widget->parentWidget() : nullptr; w; w = w->parentWidget())
        if (auto* split = qobject_cast<SplitView*>(w)) return split;
    return nullptr;
}

static void swapTabs(QTabBar* bar, int i, int j) // the tabs between them keep their places
{
    if (i > j) std::swap(i, j);
    if (i == j) return;
    bar->moveTab(j, i);
    bar->moveTab(i + 1, j);
}

static DetachedWindow* detachedOf(const QTreeWidgetItem* item) // only if it still exists
{
    const QObject* window = item ? item->data(0, WindowRole).value<QObject*>() : nullptr;
    for (QWidget* top : QApplication::topLevelWidgets())
        if (top == window) return dynamic_cast<DetachedWindow*>(top);
    return nullptr;
}

// macOS: buttons in capsules (Look_mac.mm); its menu only Icon Only, Icon and Text, Text Only, as AppKit's
static void capsules(QToolBar* bar, const QMargins& margins, QActionGroup* styles)
{
#ifdef Q_OS_MACOS
    bar->setProperty("capsules", true);
    bar->setToolButtonStyle(Qt::ToolButtonIconOnly);
    bar->setContentsMargins(margins);
    bar->setContextMenuPolicy(Qt::CustomContextMenu);
    QObject::disconnect(bar, &QWidget::customContextMenuRequested, nullptr, nullptr); // instead of the window's menu
    QObject::connect(bar, &QWidget::customContextMenuRequested, bar, [bar, styles](const QPoint& at) {
        QMenu menu;
        menu.addActions(styles->actions());
        look::popUp(&menu, bar, at);
    });
#endif
}

static QColor lineColor() // 20% text on the window colour
{
    const QPalette palette = QApplication::palette();
    const QColor window = palette.color(QPalette::Window), text = palette.color(QPalette::WindowText);
    return QColor((window.red() * 4 + text.red()) / 5, (window.green() * 4 + text.green()) / 5, (window.blue() * 4 + text.blue()) / 5);
}

MainWindow::MainWindow(QWidget* parent)
    : QMainWindow(parent),
      configDir_(QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation)),
      store_(configDir_ + QStringLiteral("/connections.json")),
      settings_(new QSettings(configDir_ + QStringLiteral("/portal-mux.conf"), QSettings::IniFormat, this))
{
    setWindowTitle(QStringLiteral("Portal Mux"));
    // before menuBar(): on macOS it creates the native window
    if (windowEffects::translucencyPossible()) setAttribute(Qt::WA_TranslucentBackground);
    if (QFont font; font.fromString(settings_->value(QStringLiteral("font/main")).toString())) QApplication::setFont(font);
    applyColorScheme(settings_);
    resize(1280, 800);
    QDir().mkpath(configDir_);

    auto* newAction = new QAction(icons::lucide("plus"), tr("&New Connection…"), this);
    newAction->setShortcut(QKeySequence::New);
    newGroupAction_ = new QAction(icons::lucide("folder-plus"), tr("New &Group…"), this);
    connect(newGroupAction_, &QAction::triggered, this, [this] { nameGroup({}); });
    moveUpAction_ = new QAction(icons::lucide("arrow-up"), tr("Move &Up"), this);
    connect(moveUpAction_, &QAction::triggered, this, [this] { stepSelected(true); });
    moveDownAction_ = new QAction(icons::lucide("arrow-down"), tr("Move Do&wn"), this);
    connect(moveDownAction_, &QAction::triggered, this, [this] { stepSelected(false); });
    auto* moveToMenu = new QMenu(this);
    moveToAction_ = new QAction(icons::lucide("folder-input"), tr("Move to &Group"), this);
    moveToAction_->setMenu(moveToMenu);
    connect(moveToMenu, &QMenu::aboutToShow, this, [this, moveToMenu] {
        moveToMenu->clear();
        const Connection* c = store_.find(selectedId());
        if (!c) return;
        const std::string id = c->id, now = c->group;
        for (const QString& group : QStringList{QString()} + groupList()) {
            QAction* a = moveToMenu->addAction(group.isEmpty() ? tr("No Group") : group, this, [this, id, group] { moveToGroup(id, group); });
            a->setCheckable(true);
            a->setChecked(group.toStdString() == now);
            a->setEnabled(!a->isChecked());
            if (group.isEmpty()) moveToMenu->addSeparator();
        }
    });
    editAction_ = new QAction(icons::lucide("pencil"), tr("&Edit…"), this);
    editAction_->setShortcut(Qt::Key_F2);
    duplicateAction_ = new QAction(icons::lucide("copy"), tr("D&uplicate"), this);
    deleteAction_ = new QAction(icons::lucide("trash"), tr("&Delete"), this);
    deleteAction_->setShortcut(QKeySequence::Delete);
    connectAction_ = new QAction(icons::lucide("plug"), tr("&Connect"), this);
    sftpAction_ = new QAction(icons::lucide("folders"), tr("Open &SFTP Browser"), this);
    for (QAction* a : {editAction_, deleteAction_, connectAction_}) a->setShortcutContext(Qt::WidgetShortcut);

    fullScreenAction_ = new QAction(this);
    fullScreenAction_->setShortcut(QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_F));
    screenshotAction_ = new QAction(icons::lucide("camera"), tr("Copy Screenshot to Clip&board"), this);
    screenshotAction_->setIconText(tr("Screenshot"));
    viewOnlyAction_ = new QAction(icons::lucide("eye"), tr("&View Only"), this);
    clipboardAction_ = new QAction(icons::lucide("clipboard"), tr("C&lipboard Sharing"), this);
    localCursorAction_ = new QAction(icons::lucide("mouse-pointer-2"), tr("Show Local &Cursor"), this);
    grabKeysAction_ = new QAction(icons::lucide("keyboard"), tr("&Grab All Possible Keys"), this);
    grabKeysAction_->setIconText(tr("Grab Keys"));
    grabKeysAction_->setToolTip(tr("Send every key to the remote side, Alt+Tab and this window's shortcuts too"));
    scaleAction_ = new QAction(icons::lucide("scaling"), tr("&Scale Remote Screen to Fit Window Size"), this);
    scaleAction_->setIconText(tr("Scale"));
    disconnectAction_ = new QAction(icons::lucide("x"), tr("&Close"), this);
    disconnectAction_->setToolTip(tr("Disconnects and closes this tab (in a split, this terminal)"));
    reconnectAction_ = new QAction(icons::lucide("refresh-cw"), tr("&Reconnect"), this);
    connect(reconnectAction_, &QAction::triggered, this, [this] {
        if (RemoteView* view = currentView()) emit view->reconnectRequested();
        else if (auto* terminal = terminalOf(currentPage())) emit terminal->reconnectRequested();
    });
    snippetsMenu_ = new QMenu(tr("S&nippets"), this);
    snippetsMenu_->setIcon(icons::lucide("scroll-text"));
    snippetsMenu_->menuAction()->setIconText(tr("Snippets"));
    snippetsMenu_->setToolTipsVisible(true);
    connect(snippetsMenu_, &QMenu::aboutToShow, this, &MainWindow::fillSnippetsMenu);
    // scancodes for RDP etc., keysyms for VNC
    sendKeysMenu_ = new QMenu(tr("Send &Keys"), this);
    sendKeysMenu_->setIcon(icons::lucide("command"));
    sendKeysMenu_->menuAction()->setIconText(tr("Send Keys"));
    auto key = [](uint32_t xtScancode, uint32_t keysym) {
        rdc::KeyEvent k;
        k.scancode = xtScancode;
        k.keysym = keysym;
        return k;
    };
    const rdc::KeyEvent ctrl = key(0x1D, 0xffe3), alt = key(0x38, 0xffe9);
    auto addKeys = [this](const QString& text, std::vector<rdc::KeyEvent> keys) {
        sendKeysMenu_->addAction(text, this, [this, keys] {
            if (RemoteView* view = currentView()) view->sendKeys(keys);
        });
    };
    addKeys(tr("Ctrl+Alt+Del"), {ctrl, alt, key(0x153, 0xffff)});
    addKeys(tr("Print Screen"), {key(0x137, 0xff61)});
    sendKeysMenu_->addSeparator();
    for (uint32_t i = 0; i < 12; ++i) addKeys(tr("Ctrl+Alt+F%1").arg(i + 1), {ctrl, alt, key(i < 10 ? 0x3B + i : 0x57 + i - 10, 0xffbe + i)});
    viewMenu_ = new QMenu(tr("&View"), this);
    viewMenu_->setIcon(icons::lucide("monitor"));
    keyboardMenu_ = new QMenu(tr("&Keyboard"), this);
    keyboardMenu_->setIcon(icons::lucide("keyboard"));
    addAction(fullScreenAction_); // its shortcut must work with the menu bar hidden
    paletteAction_ = new QAction(icons::lucide("search"), tr("Command &Palette…"), this);
    paletteAction_->setShortcut(QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_P));
    paletteAction_->setShortcutContext(Qt::ApplicationShortcut); // detached windows too
    connect(paletteAction_, &QAction::triggered, this, &MainWindow::showPalette);
    addAction(paletteAction_);
    const std::pair<QAction*, void (RemoteView::*)(bool)> toggles[] = {
        {viewOnlyAction_, &RemoteView::setViewOnly},   {clipboardAction_, &RemoteView::setClipboardSharing},
        {localCursorAction_, &RemoteView::setLocalCursor}, {grabKeysAction_, &RemoteView::setGrabKeys},
        {scaleAction_, &RemoteView::setScaled}};
    for (auto [action, set] : toggles) {
        action->setCheckable(true);
        connect(action, &QAction::triggered, this, [this, set](bool on) {
            if (RemoteView* view = currentView()) (view->*set)(on);
        });
    }
    connect(fullScreenAction_, &QAction::triggered, this, [this] {
        if (QWidget* page = currentPage(); page && page->property("monitorParts").isValid()) return toggleMonitors(page);
        QWidget* window = activeDetached() ? static_cast<QWidget*>(activeDetached()) : this;
        window->setWindowState(window->windowState() ^ Qt::WindowFullScreen);
    });
    connect(screenshotAction_, &QAction::triggered, this, [this] {
        if (RemoteView* view = currentView()) QGuiApplication::clipboard()->setImage(view->screenshot());
    });
    connect(disconnectAction_, &QAction::triggered, this, [this] {
        DetachedWindow* window = activeDetached();
        auto* split = qobject_cast<SplitView*>(window ? window->page() : tabs_->currentWidget());
        if (split && split->count() > 1) delete split->current(); // the others stay
        else if (window) delete window->page();                   // its window closes with it
        else delete tabs_->currentWidget();
    });
    typeAllAction_ = new QAction(icons::lucide("radio"), tr("Type in &All Terminals"), this);
    typeAllAction_->setCheckable(true);
    typeAllAction_->setToolTip(tr("What you type or paste in one terminal goes to every connected terminal too"));
    connect(typeAllAction_, &QAction::toggled, this, [this](bool on) { typeAllCell_->setVisible(on); });
    splitMenu_ = new QMenu(tr("S&plit"), this);
    splitMenu_->setIcon(icons::lucide("columns-2"));
    splitMenu_->menuAction()->setToolTip(tr("The same connection again, beside this terminal in the same tab"));
    for (auto [icon, text, orientation] : {std::tuple{"columns-2", tr("Split &Right"), Qt::Horizontal}, {"rows-2", tr("Split &Down"), Qt::Vertical}})
        splitMenu_->addAction(icons::lucide(icon), text, this, [this, orientation] {
            if (TerminalView* terminal = terminalOf(currentPage()); terminal && splitOf(terminal)) emit terminal->splitRequested(orientation);
        });
    copyKeyAction_ = new QAction(icons::lucide("key-round"), tr("Copy My &Key to Server…"), this);
    copyKeyAction_->setToolTip(tr("Adds one of your SSH keys to the server's authorized keys, so it lets you in without a password"));
    connect(copyKeyAction_, &QAction::triggered, this, &MainWindow::copyKeyToServer);
    filesAction_ = new QAction(icons::lucide("panel-left"), tr("&Files"), this);
    filesAction_->setCheckable(true);
    filesAction_->setToolTip(tr("The files beside the terminal (SFTP for SSH): open, upload, download, following its folder"));
    connect(filesAction_, &QAction::triggered, this, [this](bool on) {
        TerminalView* terminal = terminalOf(currentPage());
        if (!terminal || !terminal->sidePanel()) return;
        settings_->setValue(QStringLiteral("terminal/filePanel"), on);
        terminal->setSidePanelShown(on);
        if (on && terminal->property("sessionState").toInt() == int(SessionState::Connected))
            if (auto* files = qobject_cast<SftpView*>(terminal->sidePanel())) files->start(terminal->takeTypedPassword());
    });
    pagesAction_ = new QAction(icons::lucide("panel-left"), tr("&Pages"), this);
    pagesAction_->setCheckable(true);
    pagesAction_->setChecked(settings_->value(QStringLiteral("guest/pages"), true).toBool());
    pagesAction_->setToolTip(tr("The list of pages beside a VM's console; off: the console fills the tab"));
    connect(pagesAction_, &QAction::toggled, this, [this](bool on) {
        settings_->setValue(QStringLiteral("guest/pages"), on);
        for (auto* guest : findChildren<GuestTab*>()) guest->setPagesShown(on);
    });
    detachAction_ = new QAction(icons::lucide("external-link"), tr("&Detach Tab"), this);
    detachAction_->setToolTip(tr("This session in its own window; closing the window puts it back"));
    connect(detachAction_, &QAction::triggered, this, [this] { detachTab(tabs_->currentIndex()); });
    connect(qApp, &QGuiApplication::focusWindowChanged, this, [this] { updateSessionActions(); }); // actions follow the active window

    QMenu* file = menuBar()->addMenu(tr("&File"));
    file->addAction(newAction);
    file->addAction(newGroupAction_);
    file->addAction(icons::lucide("zap"), tr("&Quick Connection…"), this, &MainWindow::quickConnect);
    QMenu* recent = file->addMenu(tr("Open &Recent"));
    connect(recent, &QMenu::aboutToShow, this, [this, recent] {
        recent->clear();
        for (const QString& id : settings_->value(QStringLiteral("connections/recent")).toStringList())
            if (const Connection* c = findConnection(id.toStdString()))
                recent->addAction(QString::fromStdString(c->name), this, [this, id] { connectTo(id.toStdString()); });
        if (recent->isEmpty()) recent->addAction(tr("No recent connections"))->setEnabled(false);
        recent->addSeparator();
        recent->addAction(tr("&Clear List"), this, [this] { settings_->remove(QStringLiteral("connections/recent")); });
    });
    file->addActions({editAction_, duplicateAction_, deleteAction_, connectAction_, sftpAction_});
    file->addSeparator();
    QMenu* import = file->addMenu(tr("&Import"));
    import->addAction(tr("Portal Mux &Export…"), this, &MainWindow::importExport);
    import->addSeparator();
    import->addAction(tr("From &KRDC"), this, &MainWindow::importFromKrdc);
    import->addAction(tr("From &Remmina"), this, [this] { importFromApp(QStringLiteral("Remmina")); });
    import->addAction(tr("From &PuTTY"), this, [this] { importFromApp(QStringLiteral("PuTTY")); });
    import->addAction(tr("From &MobaXterm…"), this, [this] { importFromApp(QStringLiteral("MobaXterm")); });
    import->addAction(tr("From m&RemoteNG…"), this, [this] { importFromApp(QStringLiteral("mRemoteNG")); });
    file->addAction(tr("E&xport Connections…"), this, &MainWindow::exportConnections);
    file->addSeparator();
    file->addAction(icons::lucide("log-out"), tr("&Quit"), QKeySequence::Quit, this, &QWidget::close)->setMenuRole(QAction::QuitRole);
    QMenu* view = menuBar()->addMenu(tr("&View"));
    view->addAction(paletteAction_);
    view->addSeparator();
    auto addToggle = [&](QAction*& action, const QString& text, const char* key) {
        const QString setting = QStringLiteral("view/") + QLatin1String(key);
        action = view->addAction(text);
        action->setCheckable(true);
        action->setChecked(settings_->value(setting, true).toBool());
        connect(action, &QAction::toggled, this, [this, setting](bool on) {
            settings_->setValue(setting, on);
            applyFullScreen(isFullScreen());
        });
    };
    addToggle(toolBarAction_, tr("Show &Toolbar"), "toolBar");
#ifdef Q_OS_MACOS
    toolBarStyle_ = new QActionGroup(this);
    for (const auto& [text, key] : {std::pair{tr("Icon Only"), "icon"}, std::pair{tr("Icon and Text"), "iconAndText"}, std::pair{tr("Text Only"), "text"}}) {
        QAction* a = toolBarStyle_->addAction(text);
        a->setCheckable(true);
        a->setChecked(settings_->value(QStringLiteral("view/toolBarStyle"), QStringLiteral("icon")).toString() == QLatin1String(key));
        connect(a, &QAction::triggered, this, [this, key] {
            settings_->setValue(QStringLiteral("view/toolBarStyle"), QLatin1String(key));
            applyToolBarStyle();
        });
    }
#endif
    addToggle(tabBarAction_, tr("Show Ta&b Bar"), "tabBar");
    addToggle(statusBarAction_, tr("Show Stat&us Bar"), "statusBar");
    view->addSeparator();
    addToggle(sidebarAction_, tr("Show &Sidebar"), "sidebar");
    QAction* viewsEnd = view->addSeparator(); // the sidebar views' toggles go before it
    if (qEnvironmentVariableIsSet("PORTAL_MUX_TEST_PATTERN")) view->addAction(tr("Open Test &Pattern"), this, &MainWindow::openTestPattern); // development
    usbAction_ = new QAction(icons::lucide("usb"), tr("&USB Devices…"), this);
    usbAction_->setToolTip(tr("Hand this computer's USB devices to the VM (SPICE)"));
    connect(usbAction_, &QAction::triggered, this, &MainWindow::showUsbDevices);
    relaunchAction_ = new QAction(icons::lucide("refresh-cw"), tr("Reconnect at &Window Size"), this);
    relaunchAction_->setToolTip(tr("Quits the app on the host and starts it again at this window's size (Moonlight; with Apollo's "
                                   "virtual display the host's screen gets that size)"));
    connect(relaunchAction_, &QAction::triggered, this, [this] {
        if (RemoteView* view = currentView()) view->relaunchAtWindowSize();
    });
    sessionsMenu_ = menuBar()->addMenu(tr("Ta&bs"));
    connect(sessionsMenu_, &QMenu::aboutToShow, this, &MainWindow::fillSessionsMenu);
    sessionsMenu_->addAction(tr("No tabs"))->setEnabled(false); // macOS leaves an empty menu out of the menu bar
    toolsMenu_ = menuBar()->addMenu(tr("&Tools")); // the session's toolbar, and more: updateSessionActions()
    QMenu* settings = menuBar()->addMenu(tr("&Configuration"));
    settings->addAction(icons::lucide("settings"), tr("&Settings…"), QKeySequence::Preferences, this,
                        [this] { openSettings(); })
        ->setMenuRole(QAction::PreferencesRole);
    // placeholder; in the app menu on macOS
    settings->addAction(icons::lucide("keyboard"), tr("S&hortcuts…"), this, [this] {
        QMessageBox::information(this, tr("Shortcuts"), tr("Configurable shortcuts are coming."));
    })->setMenuRole(QAction::ApplicationSpecificRole);
#ifdef Q_OS_MACOS
    QMenu* windows = menuBar()->addMenu(tr("&Window")); // AppKit adds tiling, full screen and the windows
    windows->addAction(tr("&Minimize"), QKeySequence(Qt::CTRL | Qt::Key_M), this, [] {
        if (QWidget* w = QApplication::activeWindow()) w->showMinimized();
    });
    windows->addAction(tr("&Zoom"), this, [] {
        if (QWidget* w = QApplication::activeWindow()) w->isMaximized() ? w->showNormal() : w->showMaximized();
    });
#endif
    QMenu* help = menuBar()->addMenu(tr("&Help")); // macOS adds its menu search
    help->addAction(icons::lucide("globe"), tr("Portal Mux &Website"), this,
                    [] { QDesktopServices::openUrl(QUrl(QStringLiteral("https://github.com/remoxio/portal-mux"))); });
#ifndef Q_OS_MACOS // there it is in the app menu
    help->addSeparator();
#endif
    help->addAction(tr("&About Portal Mux"), this, [this] { showAbout(this); })->setMenuRole(QAction::AboutRole);
#ifdef Q_OS_MACOS
    look::systemMenus(windows, help);
#endif

    // in the work area's layout, not a QMainWindow toolbar
    sessionBar_ = new QToolBar(tr("Session"));
    sessionBar_->setMovable(false);
    sessionBar_->setFloatable(false);
    sessionBar_->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    sessionBar_->installEventFilter(this);
    sessionBar_->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(sessionBar_, &QWidget::customContextMenuRequested, this, [this](const QPoint& at) {
        std::unique_ptr<QMenu> menu(createPopupMenu());
        look::popUp(menu.get(), sessionBar_, at);
    });
    capsules(sessionBar_, {8, 0, 8, 6}, toolBarStyle_); // under the tabs' track
    closeBar_ = new QToolBar;
    closeBar_->setMovable(false);
    closeBar_->setFloatable(false);
    closeBar_->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    closeBar_->addAction(disconnectAction_);
    capsules(closeBar_, {0, 0, 8, 6}, toolBarStyle_);
    sessionRow_ = new QWidget;
    auto* sessionRow = new QHBoxLayout(sessionRow_);
    sessionRow->setContentsMargins(0, 0, 0, 0);
    sessionRow->setSpacing(0);
    sessionRow->addWidget(sessionBar_, 1);
    sessionRow->addWidget(closeBar_);
    status_ = new QStatusBar;
    auto cell = [this](const QString& widest) {
        auto* label = new QLabel;
        label->setAlignment(Qt::AlignCenter);
        if (!widest.isEmpty()) label->setMinimumWidth(label->fontMetrics().horizontalAdvance(widest) + 14); // no jumping
        status_->addPermanentWidget(label);
        label->hide(); // until a tab fills it
        return label;
    };
    protocolCell_ = cell(QStringLiteral("Moonlight"));
    addressCell_ = cell({});
    sizeCell_ = cell(QStringLiteral("8888×8888"));
    scaleCell_ = cell(QStringLiteral("888%"));
    fpsCell_ = cell(tr("88 fps"));
    modeCell_ = cell({});
    numCell_ = cell(QStringLiteral("NUM"));
    typeAllCell_ = cell({});
    typeAllCell_->setText(tr("Typing into all terminals"));
    typeAllCell_->setToolTip(tr("Session → Type in All Terminals"));
    typeAllCell_->setObjectName(QStringLiteral("typeAll")); // in the highlight colour: styleStatusCells()
    styleStatusCells();
    numCell_->setText(QStringLiteral("NUM"));
    numCell_->setToolTip(tr("Num Lock of this computer; sessions follow it"));
    lockPoll_.setInterval(500); // shortcut: polled, no lock-state signal in Qt
    connect(&lockPoll_, &QTimer::timeout, this, &MainWindow::updateNumLockCell);
    lockPoll_.start();
    updateNumLockCell();

    fullScreenBar_ = new QToolBar(this); // floats over the session
    fullScreenBar_->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    capsules(fullScreenBar_, {8, 6, 8, 6}, toolBarStyle_);
    fullScreenBar_->setMovable(false);
    fullScreenBar_->setAutoFillBackground(true);
    fullScreenBar_->hide();
    fullScreenHold_.setSingleShot(true);
    fullScreenHold_.setInterval(2000);
    fullScreenPoll_.setInterval(100); // polled: the remote screen takes every mouse event
    connect(&fullScreenPoll_, &QTimer::timeout, this, [this] {
        const QPoint pointer = mapFromGlobal(QCursor::pos());
        if (fullScreenBar_->isHidden() && QRect(0, -3, width(), 4).contains(pointer)) {
            fullScreenBar_->adjustSize();
            fullScreenBar_->move((width() - fullScreenBar_->width()) / 2, 0);
            fullScreenBar_->show();
            fullScreenBar_->raise();
            fullScreenHold_.start();
        } else if (fullScreenBar_->isVisible() && !fullScreenHold_.isActive() &&
                   pointer.y() > fullScreenBar_->geometry().bottom() + 40) {
            fullScreenBar_->hide();
        }
    });

    activityBar_ = new ActivityBar;
    auto* splitter = splitter_ = new QSplitter;
    views_ = new QStackedWidget(splitter);
    views_->setAutoFillBackground(true); // floating over tabs can't be translucent
    tree_ = new QTreeWidget;
    tree_->setHeaderHidden(true);
    reachability_ = new Reachability(this);
    connect(reachability_, &Reachability::answered, this, [this](const QString& id, bool online) {
        online_[id] = online;
        for (QTreeWidgetItemIterator it(tree_); *it; ++it)
            if ((*it)->data(0, IdRole).toString() == id) (*it)->setData(0, OnlineRole, online);
    });
    auto* onlineTimer = new QTimer(this);
    connect(onlineTimer, &QTimer::timeout, this, [this] { checkOnline(true); });
    onlineTimer->start(60'000);
    auto* moves = new QAction(this);
    moves->setSeparator(true);
    tree_->addActions({connectAction_, sftpAction_, editAction_, duplicateAction_, deleteAction_, newAction, newGroupAction_, moves, moveUpAction_,
                       moveDownAction_, moveToAction_}); // also for their shortcuts
    tree_->setDragDropMode(QAbstractItemView::InternalMove); // a connection onto a group; the drop is ours (eventFilter)
    tree_->viewport()->installEventFilter(this);
    auto* reloadSshConfig = new QAction(icons::lucide("refresh-cw"), tr("&Reload ~/.ssh/config"), this);
    connect(reloadSshConfig, &QAction::triggered, this, [this] { rebuildTree(selectedId()); });
    tree_->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(tree_, &QWidget::customContextMenuRequested, this, [this, reloadSshConfig](const QPoint& at) {
        QMenu menu;
        menu.addActions(tree_->actions());
        const QTreeWidgetItem* item = tree_->itemAt(at);
        if (item && item->data(0, FoldRole) == QStringLiteral("readonly:") + sshConfigGroup()) {
            menu.addSeparator();
            menu.addAction(reloadSshConfig); // on the SSH config group only
        }
        if (item && item->data(0, FoldRole).toString().startsWith(QLatin1String("group:"))) {
            menu.addSeparator();
            menu.addAction(icons::lucide("settings"), tr("&Group Settings…"), this, [this, group = item->text(0)] { editGroup(group); });
        }
        look::popUp(&menu, tree_->viewport(), at);
    });
    active_ = new QTreeWidget;
    active_->setHeaderHidden(true);
    active_->setContextMenuPolicy(Qt::CustomContextMenu);
    active_->setDragDropMode(QAbstractItemView::InternalMove); // a session within its group; the drop is ours (eventFilter)
    active_->invisibleRootItem()->setFlags(active_->invisibleRootItem()->flags() & ~Qt::ItemIsDropEnabled);
    active_->viewport()->installEventFilter(this);
    sessionUp_ = new QAction(icons::lucide("arrow-up"), tr("Move &Up"), this);
    sessionDown_ = new QAction(icons::lucide("arrow-down"), tr("Move Do&wn"), this);
    sessionSort_ = new QAction(icons::lucide("arrow-down-a-z"), tr("&Sort by Name"), this);
    for (QAction* step : {sessionUp_, sessionDown_})
        connect(step, &QAction::triggered, this, [this, up = step == sessionUp_] {
            if (const QTreeWidgetItem* next = sessionNeighbour(up))
                swapTabs(tabs_->tabBar(), active_->currentItem()->data(0, IdRole).toInt(), next->data(0, IdRole).toInt());
        });
    connect(sessionSort_, &QAction::triggered, this, &MainWindow::sortSessions);
    for (QTreeWidget* page : {tree_, active_}) {
        page->setFrameShape(QFrame::NoFrame);
        page->setItemDelegate(new ElidingDelegate(page));
    }
    treeFolding_ = new Folding(tree_, settings_, QStringLiteral("folded/connections"), FoldRole);
    sessionsFolding_ = new Folding(active_, settings_, QStringLiteral("folded/sessions"), FoldRole);
    filter_ = new QLineEdit;
    filter_->setPlaceholderText(tr("Search"));
    filter_->setToolTip(tr("Name or address; Enter connects to the selected match (Ctrl+F)"));
    filter_->setClearButtonEnabled(true);
    filter_->installEventFilter(this);
    auto* connectionsPage = new QWidget;
    auto* connectionsLayout = new QVBoxLayout(connectionsPage);
    connectionsLayout->setContentsMargins(0, 0, 0, 0);
    connectionsLayout->setSpacing(0);
    auto* filterRow = new QHBoxLayout;
    filterRow->setContentsMargins(6, 4, 6, 4);
    filterRow->addWidget(filter_);
    connectionsLayout->addLayout(filterRow);
    connectionsLayout->addWidget(tree_, 1);
    const QStringList hiddenViews = settings_->value(QStringLiteral("window/hiddenViews")).toStringList();
    auto addView = [&](const char* key, const QIcon& icon, const QString& title, QWidget* body, const QList<QAction*>& actions,
                       const QString& menuText = {}) { // menuText: can be hidden, with this toggle in the View menu
        const bool optional = !menuText.isEmpty();
        QWidget* page = viewPage(title, body, actions);
        page->setObjectName(QLatin1String(key));
        views_->addWidget(page);
        activityBar_->addView(icon, title);
        auto* shown = new QAction(icon, title, activityBar_); // the bar's context menu, as VS Code's
        shown->setCheckable(true);
        shown->setChecked(!optional || !hiddenViews.contains(QLatin1String(key)));
        shown->setEnabled(optional);
        activityBar_->addAction(shown);
        activityBar_->setViewHidden(views_->indexOf(page), !shown->isChecked());
        sidebarViews_.push_back({QLatin1String(key), title, icon, shown});
        connect(shown, &QAction::toggled, this, [this, page](bool on) { showView(page, on); });
        if (!optional) return;
        auto* inMenu = new QAction(menuText, this);
        inMenu->setCheckable(true);
        inMenu->setChecked(shown->isChecked());
        connect(inMenu, &QAction::toggled, shown, &QAction::setChecked);
        connect(shown, &QAction::toggled, inMenu, &QAction::setChecked);
        view->insertAction(viewsEnd, inMenu);
        viewToggles_ << inMenu;
    };
    connect(activityBar_, &ActivityBar::clicked, this, [this](int view) {
        if (sidebarMode_ == SidebarMode::Docked) setSidebar(SidebarMode::Docked, view);
        else if (sidebarMode_ == SidebarMode::Overlay && view == views_->currentIndex()) setSidebar(SidebarMode::Collapsed, view);
        else setSidebar(SidebarMode::Overlay, view);
    });
    connect(activityBar_, &ActivityBar::doubleClicked, this, [this](int view) {
        setSidebar(sidebarMode_ == SidebarMode::Docked ? SidebarMode::Collapsed : SidebarMode::Docked, view);
    });
    // a button can't take the toolbar action's icon
    auto* sidebarNew = new QAction(icons::lucide("plus"), newAction->text(), this);
    connect(sidebarNew, &QAction::triggered, newAction, &QAction::trigger);
    addView("connections", icons::lucide("network"), tr("Connections"), connectionsPage, {newGroupAction_, sidebarNew, editAction_, deleteAction_, moveUpAction_, moveDownAction_, moveToAction_});
#ifdef PORTAL_MUX_LIBVIRT
    auto* vmView = kvm_ = new VmView(settings_);
    connect(vmView, &VmView::vmsChanged, this, &MainWindow::updateStatusInfo);
    connect(vmView, &VmView::openRequested, this, &MainWindow::openVmConsole);
    connect(vmView, &VmView::hostRequested, this, &MainWindow::openKvmHost);
    connect(vmView, &VmView::message, this, [this](const QString& text) { status_->showMessage(text, 5000); });
    addView("kvm", icons::lucide("monitor-cog"), tr("KVM Manager"), vmView, vmView->titleActions(), tr("Show &KVM Manager"));
#endif
    proxmox_ = new ProxmoxView(settings_, configDir_);
    connect(proxmox_, &ProxmoxView::openRequested, this, [this](const QString& key) { proxmoxTab(key); });
    connect(proxmox_, &ProxmoxView::consoleReady, this, &MainWindow::openProxmoxConsole);
    connect(proxmox_, &ProxmoxView::terminalReady, this, &MainWindow::openProxmoxTerminal);
    connect(proxmox_, &ProxmoxView::nodeRequested, this, [this](ProxmoxClient* client, const QString& node) {
        const QString name = QStringLiteral("proxmoxnode:%1/%2").arg(QString::fromStdString(client->server().id), node);
        if (auto* tab = findChild<ProxmoxNode*>(name)) return showPage(tab);
        auto* tab = new ProxmoxNode(client, node);
        tab->setObjectName(name);
        tab->setProperty("protocol", QStringLiteral("Proxmox"));
        connect(client, &QObject::destroyed, tab, &QObject::deleteLater);
        addSessionTab(tab, tab->name(), QString::fromStdString(client->server().name));
    });
    connect(proxmox_, &ProxmoxView::message, this, [this](const QString& text) { status_->showMessage(text, 8000); });
    addView("proxmox", icons::brand("proxmox-line"), tr("Proxmox"), proxmox_, proxmox_->titleActions(), tr("Show Pro&xmox"));
    setSshServersEditor(settings_, [this](QWidget* parent) { openSettings(QStringLiteral("sshServers"), parent); });
    setLoginsEditor(settings_, [this](QWidget* parent) { openSettings(QStringLiteral("logins"), parent); });
    hyperv_ = new HyperVView(settings_, configDir_);
    connect(hyperv_, &HyperVView::openRequested, this, &MainWindow::openHyperVConsole);
    connect(hyperv_, &HyperVView::message, this, [this](const QString& text) { status_->showMessage(text, 8000); });
    addView("hyperv", icons::lucide("grid-2x2"), tr("Hyper-V Manager"), hyperv_, hyperv_->titleActions(), tr("Show &Hyper-V Manager"));
    azure_ = new AzureView(settings_);
    connect(azure_, &AzureView::openRequested, this, &MainWindow::openAzureConsole);
    connect(azure_, &AzureView::connectRequested, this, [this](const Connection& c) { openSession(c); });
    connect(azure_, &AzureView::message, this, [this](const QString& text) { status_->showMessage(text, 8000); });
    addView("azure", icons::brand("azure-line"), tr("Azure"), azure_, azure_->titleActions(), tr("Show &Azure"));
    addView("active", icons::lucide("panels-top-left"), tr("Tabs"), active_, {sessionUp_, sessionDown_, sessionSort_});
    sidebarSeparator_ = new QAction(activityBar_);
    sidebarSeparator_->setSeparator(true);
    sidebarSettings_ = new QAction(icons::lucide("settings"), tr("&Settings…"), activityBar_);
    connect(sidebarSettings_, &QAction::triggered, this, [this] { openSettings(QStringLiteral("sidebar")); });
    applyViewOrder();
    const QString savedView = settings_->value(QStringLiteral("window/sidebarView")).toString();
    for (int i = 0; i < views_->count(); ++i)
        if (views_->widget(i)->objectName() == savedView && !hiddenViews.contains(savedView)) views_->setCurrentIndex(i);
    sidebarMode_ = settings_->value(QStringLiteral("window/sidebarCollapsed"), false).toBool() ? SidebarMode::Collapsed : SidebarMode::Docked;
    panelWidth_ = std::max(120, settings_->value(QStringLiteral("window/sidebarWidth"), 300).toInt());
    activityBar_->setCurrent(sidebarMode_ == SidebarMode::Docked ? views_->currentIndex() : -1);
    auto* work = new QWidget(splitter);
    auto* workLayout = new QVBoxLayout(work);
    workLayout->setContentsMargins(0, 0, 0, 0);
    workLayout->setSpacing(0);
    tabs_ = new SessionTabs;
    tabs_->setToolBar(sessionRow_);
    workLayout->addWidget(tabs_, 1);
    workLayout->addWidget(status_);
    tabs_->setTabsClosable(settings_->value(QStringLiteral("tabs/closeButtons"), true).toBool());
    tabs_->setMovable(true);
    tabs_->tabBar()->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(tabs_->tabBar(), &QWidget::customContextMenuRequested, this, [this](const QPoint& pos) {
        const int index = tabs_->tabBar()->tabAt(pos);
        if (index < 0) return;
        QMenu menu;
        const QPointer<QWidget> page = tabs_->widget(index); // another tab may close while the menu is open
        menu.addAction(detachAction_->icon(), tr("&Detach"), this, [this, page] {
            if (page) detachTab(tabs_->indexOf(page));
        });
        menu.addAction(icons::lucide("x"), tr("&Close"), this, [this, page] {
            if (page) closeTab(tabs_->indexOf(page));
        });
        look::popUp(&menu, tabs_->tabBar(), pos);
    });
    splitter->setStretchFactor(1, 1);
    splitter->setCollapsible(0, false);
    connect(splitter, &QSplitter::splitterMoved, this, [this] { panelWidth_ = splitter_->sizes().value(0, panelWidth_); });
    splitter->installEventFilter(this); // panel keeps its width on resize
    splitter->setSizes({panelWidth_, 1000});
    body_ = new QWidget;
    auto* bodyLayout = new QHBoxLayout(body_);
    bodyLayout->setContentsMargins(0, 1, 0, 0);
    bodyLayout->setSpacing(0); // meet: one rectangle to blur
    bodyLayout->addWidget(activityBar_);
    bodyLayout->addWidget(splitter, 1);
    setCentralWidget(body_);
    applyToolBarStyle();
    body_->installEventFilter(this);
    activityBar_->installEventFilter(this);
    overlayGrip_ = new QWidget(body_);
    overlayGrip_->setCursor(Qt::SizeHorCursor);
    overlayGrip_->hide();
    if (restoreGeometry(settings_->value(QStringLiteral("window/geometry")).toByteArray()))
        setWindowState(windowState() & ~Qt::WindowFullScreen);

    if (testAttribute(Qt::WA_TranslucentBackground)) {
        for (QWidget* w : std::initializer_list<QWidget*>{menuBar(), work, sessionRow_, sessionBar_, closeBar_, status_, tabs_, splitter->handle(1)})
            w->setAutoFillBackground(true);
        views_->installEventFilter(this);
    }

    connect(newAction, &QAction::triggered, this, [this] {
        Connection c;
        if (QTreeWidgetItem* item = tree_->currentItem()) {
            QTreeWidgetItem* group = item->data(0, IdRole).toString().isEmpty() ? item : item->parent();
            if (group && !group->data(0, ReadOnlyRole).toBool()) c.group = group->text(0).toStdString();
        }
        editConnection(c);
    });
    connect(editAction_, &QAction::triggered, this, [this] {
        if (const QString group = selectedGroup(); !group.isEmpty()) return nameGroup(group);
        const Connection* c = findConnection(selectedId());
        if (!c) return;
        Connection copy = *c;
        if (!store_.find(copy.id)) { // ssh config is never written: edit a copy
            copy.id.clear();
            copy.group.clear();
        }
        editConnection(copy);
    });
    connect(deleteAction_, &QAction::triggered, this, &MainWindow::deleteSelected);
    connect(duplicateAction_, &QAction::triggered, this, &MainWindow::duplicateSelected);
    connect(connectAction_, &QAction::triggered, this, [this] { connectTo(selectedId()); });
    connect(sftpAction_, &QAction::triggered, this, [this] {
        const Connection* found = findConnection(selectedId());
        if (!found || !serversKnown(*found)) return;
        readSecrets(this, settings_, *found, [this](Connection c) {
            auto* view = new SftpView(rdc::SshConnection::fromConnection(c, knownHostsFile()), settings_);
            view->setProperty("protocol", QStringLiteral("SFTP"));
            view->setProperty("address", QString::fromStdString(c.username.empty() ? c.host : c.username + "@" + c.host));
            connect(view, &SftpView::closeRequested, view, &QObject::deleteLater);
            addSessionTab(view, tr("%1 (files)").arg(QString::fromStdString(c.name)), QString::fromStdString(c.host));
            view->start();
        });
    });
    connect(tree_, &QTreeWidget::itemActivated, this, [this](QTreeWidgetItem* item) {
        connectTo(item->data(0, IdRole).toString().toStdString());
    });
    connect(tree_, &QTreeWidget::currentItemChanged, this, &MainWindow::updateActions);
    for (auto [signal, icon] : {std::pair{&QTreeWidget::itemExpanded, "folder-open"}, std::pair{&QTreeWidget::itemCollapsed, "folder"}})
        connect(tree_, signal, this, [icon](QTreeWidgetItem* group) {
            if (!group->data(0, ReadOnlyRole).toBool()) group->setIcon(0, icons::lucide(icon, QPalette::PlaceholderText));
        });
    connect(filter_, &QLineEdit::textChanged, this, &MainWindow::applyFilter);
    connect(filter_, &QLineEdit::returnPressed, this, [this] { connectTo(selectedId()); });
    auto* findAction = new QAction(this); // in a session the key goes remote
    findAction->setShortcut(QKeySequence::Find);
    addAction(findAction);
    connect(findAction, &QAction::triggered, this, [this] {
        setSidebar(sidebarMode_ == SidebarMode::Docked ? SidebarMode::Docked : SidebarMode::Overlay, 0);
        filter_->setFocus();
        filter_->selectAll();
    });
    connect(active_, &QTreeWidget::currentItemChanged, this, [this](QTreeWidgetItem* item) {
        if (!item || !item->data(0, IdRole).isValid()) return;
        const QScopedValueRollback keep(keepActiveList_, true);
        tabs_->setCurrentIndex(item->data(0, IdRole).toInt());
    });
    connect(active_, &QTreeWidget::currentItemChanged, this, &MainWindow::updateSessionMoves);
    auto focusTab = [this](QTreeWidgetItem* item) {
        DetachedWindow* window = detachedOf(item);
        if (!window && !item->data(0, IdRole).isValid()) return;
        if (sidebarMode_ == SidebarMode::Overlay) setSidebar(SidebarMode::Collapsed, -1);
        if (window) {
            window->raise();
            window->activateWindow();
            window->page()->setFocus();
        } else if (RemoteView* view = currentView()) {
            view->setFocus();
        } else if (QWidget* page = tabPage()) {
            page->setFocus();
        }
    };
    connect(active_, &QTreeWidget::itemClicked, this, focusTab);
    connect(active_, &QTreeWidget::itemDoubleClicked, this, focusTab); // its second press focused the list again
    connect(active_, &QWidget::customContextMenuRequested, this, [this](QPoint at) {
        QTreeWidgetItem* item = active_->itemAt(at);
        QMenu menu;
        if (DetachedWindow* window = detachedOf(item)) {
            menu.addAction(tr("&Show Window"), window, [window] {
                window->raise();
                window->activateWindow();
            });
            menu.addAction(icons::lucide("undo-2"), tr("&Attach to the Main Window"), window, [this, window] { reattach(window); });
            menu.addAction(disconnectAction_->icon(), disconnectAction_->text(), window, [window] { delete window->page(); });
        } else if (item && item->data(0, IdRole).isValid()) {
            menu.addActions({reconnectAction_, disconnectAction_}); // the item is current: its tab is shown
        } else {
            return;
        }
        look::popUp(&menu, active_->viewport(), at);
    });
    connect(tabs_, &SessionTabs::tabCloseRequested, this, &MainWindow::closeTab);
    connect(tabs_->tabBar(), &QTabBar::tabMoved, this, &MainWindow::updateActiveList);
    connect(tabs_, &SessionTabs::currentChanged, this, [this] {
        if (isFullScreen()) setWindowState(windowState() & ~Qt::WindowFullScreen);
        tabs_->setTabIcon(tabs_->currentIndex(), QIcon());
        updateSessionActions();
        updateActiveList();
        updateWindowTitle();
        updateStatusInfo();
        status_->clearMessage(); // it was about the previous tab
        if (QWidget* page = tabs_->currentWidget()) {
            QWidget* session = page->property("sessionState").isValid() ? page : nullptr;
            for (QWidget* child : page->findChildren<QWidget*>())
                if (!session && child->property("sessionState").isValid()) session = child;
            if (session && session->property("sessionState").toInt() == int(SessionState::Connecting))
                status_->showMessage(tr("%1: Connecting…").arg(tabs_->tabText(tabs_->currentIndex()).remove(QLatin1Char('&'))));
        }
    });
    applyFullScreen(false);

    QString error;
    const bool loaded = store_.load(&error);
    if (!loaded) // load() removed an older copy: one there now is of this file
        QMessageBox::warning(this, tr("Connections"),
                             QFile::exists(store_.path() + QStringLiteral(".broken"))
                                 ? tr("Could not read %1: %2\nA copy was saved as %1.broken.").arg(store_.path(), error)
                                 : tr("Could not read %1: %2").arg(store_.path(), error));
    if (loaded && store_.ensureLocalTerminal()) saveStore(); // not over a file it could not read
    if (loaded && !settings_->value(QStringLiteral("connections/ordered")).toBool()) { // the list was sorted by name: that becomes the user's order
        store_.sortByName();
        if (saveStore()) settings_->setValue(QStringLiteral("connections/ordered"), true);
    }
    rebuildTree();
}

void MainWindow::rebuildTree(const std::string& selectId, const QString& selectGroup)
{
    const Rebuild quiet(tree_);
    tree_->clear();
    QTreeWidgetItem* selected = nullptr;
    auto addConnection = [&](QTreeWidgetItem* parent, const Connection& c, const QString& tip) {
        auto* item = parent ? new QTreeWidgetItem(parent, {QString::fromStdString(c.name)}) : new QTreeWidgetItem(tree_, {QString::fromStdString(c.name)});
        item->setIcon(0, protocolIcon(protocolLabel(c.protocol)));
        item->setToolTip(0, tip);
        item->setData(0, IdRole, QString::fromStdString(c.id));
        if (const auto known = online_.find(QString::fromStdString(c.id)); known != online_.end()) item->setData(0, OnlineRole, known->second);
        if (c.id == selectId) selected = item;
        return item;
    };
    auto address = [](const Connection& c) {
        return c.protocol == Protocol::Local ? tr("A terminal on this computer")
                                             : QStringLiteral("%1://%2").arg(QLatin1String(protocolName(c.protocol)), QString::fromStdString(c.host));
    };
    auto groupItem = [&](const QString& title, const QString& fold, int count) {
        auto* g = new QTreeWidgetItem(tree_, {title});
        QFont bold = g->font(0);
        bold.setWeight(QFont::DemiBold);
        g->setFont(0, bold);
        g->setData(0, FoldRole, fold);
        g->setData(0, CountRole, count);
        g->setFlags(g->flags() & ~Qt::ItemIsDragEnabled);
        return g;
    };
    // as the user ordered them: ungrouped first, then each group, ~/.ssh/config last
    for (const Connection& c : store_.all())
        if (c.group.empty()) addConnection(nullptr, c, address(c));
    QList<QTreeWidgetItem*> folds;
    for (const QString& name : groupList()) {
        const auto inside = std::count_if(store_.all().begin(), store_.all().end(), [&](const Connection& c) { return c.group == name.toStdString(); });
        QTreeWidgetItem* g = groupItem(name, QStringLiteral("group:") + name, int(inside));
        for (const Connection& c : store_.all())
            if (c.group == name.toStdString()) addConnection(g, c, address(c));
        if (name == selectGroup) selected = g;
        folds << g;
    }
    sshConfig_ = rdc::readSshConfig(QDir::homePath().toStdString() + "/.ssh/config");
    if (!sshConfig_.empty()) { // never merged with a same-named user group
        QTreeWidgetItem* g = groupItem(sshConfigGroup(), QStringLiteral("readonly:") + sshConfigGroup(), int(sshConfig_.size()));
        g->setIcon(0, icons::lucide("folder-lock", QPalette::PlaceholderText));
        g->setToolTip(0, tr("Hosts from ~/.ssh/config (read-only; Edit saves a copy)"));
        g->setData(0, ReadOnlyRole, true);
        for (const Connection& c : sshConfig_) {
            QTreeWidgetItem* item = addConnection(g, c, QStringLiteral("ssh://%1%2").arg(c.username.empty() ? QString() : QString::fromStdString(c.username) + u'@',
                                                                                        QString::fromStdString(c.host)));
            item->setFlags(item->flags() & ~Qt::ItemIsDragEnabled);
        }
        folds << g;
    }
    for (QTreeWidgetItem* g : folds) {
        treeFolding_->apply(g);
        if (!g->data(0, ReadOnlyRole).toBool())
            g->setIcon(0, icons::lucide(g->isExpanded() && g->childCount() ? "folder-open" : "folder", QPalette::PlaceholderText));
    }
    if (selected) tree_->setCurrentItem(selected);
    applyFilter();
    updateActions();
    checkOnline(false);
}

void MainWindow::checkOnline(bool all)
{
    if (!settings_->value(QStringLiteral("connections/checkOnline"), true).toBool()) {
        online_.clear();
        for (QTreeWidgetItemIterator it(tree_); *it; ++it) (*it)->setData(0, OnlineRole, QVariant());
        return;
    }
    std::vector<Reachability::Target> targets;
    auto add = [&](const Connection& c) {
        static const std::set<Protocol> network{Protocol::RDP, Protocol::VNC, Protocol::SPICE, Protocol::SSH, Protocol::Telnet, Protocol::Moonlight};
        const QString id = QString::fromStdString(c.id);
        // through an SSH server it isn't reachable from here
        if (!network.count(c.protocol) || c.host.empty() || !c.option("tunnel").empty() || !c.option("jumpHost").empty() || (!all && online_.count(id)))
            return;
        targets.push_back({id, QString::fromStdString(c.host), quint16(c.effectivePort())});
    };
    for (const Connection& c : store_.all()) add(c);
    for (const Connection& c : sshConfig_) add(c);
    reachability_->check(targets);
}

void MainWindow::applyFilter()
{
    const QString text = filter_->text().trimmed();
    auto matches = [&text](const QTreeWidgetItem* item) {
        return item->text(0).contains(text, Qt::CaseInsensitive) || item->toolTip(0).contains(text, Qt::CaseInsensitive);
    };
    QTreeWidgetItem* first = nullptr;
    auto show = [&](QTreeWidgetItem* item, bool visible) {
        item->setHidden(!visible);
        if (visible && !first) first = item;
    };
    for (int i = 0; i < tree_->topLevelItemCount(); ++i) {
        QTreeWidgetItem* top = tree_->topLevelItem(i);
        if (!top->data(0, IdRole).toString().isEmpty()) {
            show(top, matches(top));
            continue;
        }
        const bool wholeGroup = top->text(0).contains(text, Qt::CaseInsensitive);
        int shown = 0;
        for (int j = 0; j < top->childCount(); ++j) {
            show(top->child(j), wholeGroup || matches(top->child(j)));
            shown += !top->child(j)->isHidden();
        }
        top->setHidden(shown == 0 && !(wholeGroup && !top->childCount())); // an empty group shows unless searched past
    }
    QTreeWidgetItem* current = tree_->currentItem();
    if (!text.isEmpty() && first && (!current || current->isHidden() || current->data(0, IdRole).toString().isEmpty()))
        tree_->setCurrentItem(first);
}

int MainWindow::sidebarOpacity(bool expanded) const
{
    const int fallback = expanded ? 85 : 100;
    return std::clamp(settings_->value(expanded ? QStringLiteral("sidebar/opacity") : QStringLiteral("sidebar/collapsedOpacity"), fallback)
                          .toInt(), 0, 100) / 5 * 5;
}

bool MainWindow::sidebarBlur(bool expanded) const
{
    return settings_->value(expanded ? QStringLiteral("sidebar/blur") : QStringLiteral("sidebar/collapsedBlur"), true).toBool();
}

bool MainWindow::applySidebar()
{
    if (!testAttribute(Qt::WA_TranslucentBackground)) return true;
    // floating panel is opaque: blur can't show the session
    const bool expanded = sidebarMode_ == SidebarMode::Docked;
    const int opacity = sidebarOpacity(expanded);
    QRect side(activityBar_->mapTo(this, QPoint()), activityBar_->size());
    if (expanded && views_->isVisible()) side = side.united(QRect(views_->mapTo(this, QPoint()), views_->size()));
    const bool wantBlur = sidebarBlur(expanded) && opacity < 100 && activityBar_->isVisible();
    const bool blurred = windowEffects::setBlurBehind(this, wantBlur, side);
    const bool waiting = wantBlur && !blurred && blurPending_; // opaque until the compositor answers: no flash
    QColor tint = QApplication::palette().color(QPalette::Window);
    tint.setAlpha(waiting ? 255 : opacity * 255 / 100);
    QColor opaque = tint;
    opaque.setAlpha(255);
    for (QWidget* w : std::initializer_list<QWidget*>{activityBar_, views_}) {
        const QColor color = w == views_ && sidebarMode_ == SidebarMode::Overlay ? opaque : tint;
        QPalette palette = w->palette();
        if (palette.color(QPalette::Window) != color) {
            palette.setColor(QPalette::Window, color);
            palette.setColor(QPalette::Base, Qt::transparent);
            w->setPalette(palette);
        }
        w->setAutoFillBackground(true);
    }
#ifdef Q_OS_MACOS
    // AppKit's sidebar selection: faint, text unchanged
    const QColor faint = tint.lightness() < 128 ? QColor(255, 255, 255, 31) : QColor(0, 0, 0, 26);
    const QColor text = QApplication::palette().color(QPalette::Text);
    for (QTreeView* list : views_->findChildren<QTreeView*>()) {
        QPalette palette = list->palette();
        if (palette.color(QPalette::Highlight) == faint && palette.color(QPalette::HighlightedText) == text) continue;
        palette.setColor(QPalette::Highlight, faint);
        palette.setColor(QPalette::HighlightedText, text);
        list->setPalette(palette);
    }
#endif
    return !waiting;
}

void MainWindow::showEvent(QShowEvent* event)
{
    QMainWindow::showEvent(event);
    if (!testAttribute(Qt::WA_TranslucentBackground)) return;
    // Wayland announces blur asynchronously; retry ~1s
    auto retry = std::make_shared<std::function<void(int)>>();
    *retry = [this, retry](int left) {
        blurPending_ = left > 0;
        if (applySidebar()) blurPending_ = false;
        else QTimer::singleShot(50, this, [retry, left] { (*retry)(left - 1); });
    };
    (*retry)(QGuiApplication::platformName() == QLatin1String("wayland") ? 20 : 0);
}

QFont MainWindow::terminalFont() const
{
    QFont font = look::systemFont(QFontDatabase::FixedFont);
    if (const QString saved = settings_->value(QStringLiteral("font/terminal")).toString(); !saved.isEmpty()) font.fromString(saved);
    return font;
}

void MainWindow::configureTerminal(TerminalView* terminal)
{
    const QFont font = terminalFont();
    const QString family = terminal->property("ownFont").toString();
    const int size = terminal->property("ownFontSize").toInt();
    terminal->configure(family.isEmpty() ? font.family() : family, size > 0 ? size : font.pointSize(),
                        terminal->property("scrollback").toInt());
    const QString colors = terminal->property("ownColors").toString();
    terminal->setColorScheme((colors.isEmpty() ? settings_->value(QStringLiteral("terminal/colors")).toString() : colors).toStdString());
}

void MainWindow::quickConnect()
{
    QDialog dialog(this);
    dialog.setWindowTitle(tr("Quick Connection"));
    auto* protocol = new QComboBox;
    for (Protocol p : {Protocol::RDP, Protocol::VNC, Protocol::SPICE, Protocol::SSH, Protocol::Telnet})
        protocol->addItem(QString::fromLatin1(protocolName(p)).toUpper(), int(p));
    protocol->setCurrentIndex(std::max(0, protocol->findData(settings_->value(QStringLiteral("quick/protocol")).toInt())));
    protocol->setToolTip(tr("Protocol for an address that names none"));
    auto* address = new QLineEdit;
    address->setMinimumWidth(address->fontMetrics().averageCharWidth() * 44);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Cancel);
    QPushButton* go = buttons->addButton(tr("&Connect"), QDialogButtonBox::AcceptRole);
    go->setDefault(true);
    go->setEnabled(false);
    connect(address, &QLineEdit::textChanged, go, [go](const QString& text) { go->setEnabled(!text.trimmed().isEmpty()); });
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, [&] {
        settings_->setValue(QStringLiteral("quick/protocol"), protocol->currentData());
        if (openAddress(address->text(), Protocol(protocol->currentData().toInt()))) dialog.accept();
    });
    auto* form = new QFormLayout;
    form->addRow(tr("&Protocol:"), protocol);
    look::hintedRow(form, tr("&Address:"), address, tr("A host, user@host:port, or an rdp://, vnc://, spice:// or ssh:// address. Nothing is saved."));
    auto* layout = new QVBoxLayout(&dialog);
    layout->addLayout(form);
    layout->addWidget(buttons);
    dialog.exec();
}

void MainWindow::openSettings(const QString& page, QWidget* parent)
{
    QDialog dialog(parent ? parent : this);
    dialog.setWindowTitle(tr("Settings"));
    // pages apply at once; Cancel restores these as last applied
    const QStringList groups = {QStringLiteral("appearance"), QStringLiteral("sidebar"), QStringLiteral("tabs"), QStringLiteral("font"),
                                QStringLiteral("sshServers"), QStringLiteral("logins"), QStringLiteral("terminal"), QStringLiteral("connections")};
    auto current = [this, groups] {
        QMap<QString, QVariant> values;
        for (const QString& key : settings_->allKeys())
            if (groups.contains(key.section(QLatin1Char('/'), 0, 0)) || key == QLatin1String("window/hiddenViews") || key == QLatin1String("session/reopenTabs"))
                values[key] = settings_->value(key);
        return values;
    };
    QMap<QString, QVariant> applied = current();

    auto* appearance = new QGroupBox(tr("Appearance"));
    auto* schemes = new QHBoxLayout(appearance);
    const QString scheme = settings_->value(QStringLiteral("appearance/colorScheme")).toString();
    for (const auto& [value, name] : std::initializer_list<std::pair<QString, QString>>{
             {QString(), tr("As the system")}, {QStringLiteral("light"), tr("Light")}, {QStringLiteral("dark"), tr("Dark")}}) {
        auto* radio = new QRadioButton(name);
        radio->setChecked(scheme == value);
        schemes->addWidget(radio);
        connect(radio, &QRadioButton::toggled, &dialog, [this, value](bool on) {
            if (!on) return;
            if (value.isEmpty()) settings_->remove(QStringLiteral("appearance/colorScheme"));
            else settings_->setValue(QStringLiteral("appearance/colorScheme"), value);
            applyColorScheme(settings_);
        });
    }
    schemes->addStretch();
#if QT_VERSION < QT_VERSION_CHECK(6, 8, 0)
    appearance->hide(); // Qt can't choose before 6.8
#endif

    auto* sidebar = new QGroupBox(tr("Transparency"));
    auto* box = new QVBoxLayout(sidebar);
    box->addWidget(new QLabel(tr("How much it covers the desktop behind it:")));
    auto* grid = new QGridLayout;
    box->addLayout(grid);
    auto addMode = [&](int row, const QString& name, const QString& tip, bool expanded) {
        auto* label = new QLabel(name);
        label->setToolTip(tip);
        auto* slider = new QSlider(Qt::Horizontal);
        slider->setRange(0, 20);
        slider->setPageStep(2);
        slider->setValue(sidebarOpacity(expanded) / 5);
        label->setBuddy(slider);
        auto* value = new QLabel(tr("%1%").arg(slider->value() * 5));
        value->setMinimumWidth(value->fontMetrics().horizontalAdvance(tr("%1%").arg(100)));
        auto* blur = new QCheckBox(tr("Blur the desktop behind it"));
        blur->setChecked(sidebarBlur(expanded));
        blur->setEnabled(windowEffects::blurAvailable());
        grid->addWidget(label, row, 0);
        grid->addWidget(slider, row, 1);
        grid->addWidget(value, row, 2);
        grid->addWidget(blur, row + 1, 1, 1, 2);
        auto apply = [this, slider, blur, value, expanded] {
            value->setText(tr("%1%").arg(slider->value() * 5));
            settings_->setValue(expanded ? QStringLiteral("sidebar/opacity") : QStringLiteral("sidebar/collapsedOpacity"), slider->value() * 5);
            settings_->setValue(expanded ? QStringLiteral("sidebar/blur") : QStringLiteral("sidebar/collapsedBlur"), blur->isChecked());
            applySidebar();
        };
        connect(slider, &QSlider::valueChanged, &dialog, apply);
        connect(blur, &QCheckBox::toggled, &dialog, apply);
    };
    addMode(0, tr("Open"), tr("The icon column and the panel"), true);
    addMode(2, tr("Collapsed"), tr("The icon column alone. A panel opened over the session with a click is always opaque."), false);
    grid->setColumnStretch(1, 1);
    QString note;
    if (!testAttribute(Qt::WA_TranslucentBackground)) {
        note = tr("This desktop cannot show what is behind a window.");
        sidebar->setEnabled(false);
    } else if (!windowEffects::blurAvailable()) {
#ifdef Q_OS_WIN
        note = tr("This desktop does not blur: Transparency effects are off, or it is a Remote Desktop session.");
#else
        note = tr("This desktop does not offer blur.");
#endif
    }
    if (!note.isEmpty()) box->addWidget(new QLabel(note));

    auto fontBox = [this, &dialog](const QString& title, const QString& hint, const QString& key, QFontDatabase::SystemFont kind,
                                   std::function<void(const QFont&)> apply) {
        const QFont system = look::systemFont(kind);
        auto* group = new QGroupBox(title);
        QFont current = system;
        const QString saved = settings_->value(key).toString();
        if (!saved.isEmpty()) current.fromString(saved);
        // not QFontComboBox: its filter misses Noto Sans Mono
        auto* family = new QComboBox;
        QStringList families;
        for (const QString& f : QFontDatabase::families())
            if (!QFontDatabase::isPrivateFamily(f) && (kind != QFontDatabase::FixedFont || QFontDatabase::isFixedPitch(f))) families << f;
        for (const QString& f : {system.family(), current.family()})
            if (!families.contains(f)) families << f;
        families.sort(Qt::CaseInsensitive);
        family->addItems(families);
        auto* size = new QComboBox;
        auto* reset = new QPushButton(tr("As the system"));
        auto* status = new QLabel;
        auto* sample = new QLabel(QStringLiteral("ABCDEFGHIJKLMNOPQRSTUVWXYZ abcdefghijklmnopqrstuvwxyz\näöüéèêàñç 0123456789"));
        sample->setStyleSheet(QStringLiteral("QLabel { border: 1px solid palette(mid); border-radius: 6px; padding: 8px; }"));
        sample->setTextInteractionFlags(Qt::TextSelectableByMouse);
        auto show = [=](const QFont& font, bool chosen) {
            const QSignalBlocker blockFamily(family), blockSize(size);
            family->setCurrentText(font.family());
            QList<int> sizes = QFontDatabase::standardSizes();
            if (!sizes.contains(font.pointSize())) sizes.append(font.pointSize());
            std::sort(sizes.begin(), sizes.end());
            size->clear();
            for (int s : sizes) size->addItem(QString::number(s));
            size->setCurrentText(QString::number(font.pointSize()));
            status->setText(chosen ? tr("Chosen; the system's is %1, %2").arg(system.family()).arg(system.pointSize())
                                   : tr("The system's font"));
            reset->setEnabled(chosen);
            sample->setFont(font);
        };
        show(current, !saved.isEmpty());
        auto changed = [this, system, family, size, key, show, apply] {
            QFont font = system;
            font.setFamily(family->currentText());
            font.setPointSize(size->currentText().toInt());
            settings_->setValue(key, font.toString());
            show(font, true);
            apply(font);
        };
        connect(family, &QComboBox::currentTextChanged, &dialog, changed);
        connect(size, &QComboBox::currentTextChanged, &dialog, changed);
        connect(reset, &QPushButton::clicked, &dialog, [this, system, key, show, apply] {
            settings_->remove(key);
            show(system, false);
            apply(system);
        });
        auto* layout = new QVBoxLayout(group);
        if (!hint.isEmpty()) layout->addWidget(new QLabel(hint));
        auto* pick = new QHBoxLayout;
        pick->addWidget(family, 1);
        pick->addWidget(size);
        pick->addWidget(reset);
        layout->addLayout(pick);
        layout->addWidget(status);
        layout->addWidget(sample);
        return group;
    };
    QGroupBox* mainFont = fontBox(tr("Main window font"), {}, QStringLiteral("font/main"), QFontDatabase::GeneralFont,
                                  [](const QFont& font) { QApplication::setFont(font); });
    QGroupBox* sshFont = fontBox(tr("SSH terminal"), tr("Fixed-width fonts only; connections with their own font keep it."),
                                 QStringLiteral("font/terminal"), QFontDatabase::FixedFont, [this](const QFont&) {
                                     for (TerminalView* terminal : findChildren<TerminalView*>()) configureTerminal(terminal);
                                 });
    auto* colors = new QComboBox;
    for (const ColorScheme& s : colorSchemes) colors->addItem(tr(s.label), QString::fromLatin1(s.key));
    colors->setCurrentIndex(std::max(0, colors->findData(settings_->value(QStringLiteral("terminal/colors")))));
    connect(colors, &QComboBox::currentIndexChanged, &dialog, [this, colors] {
        settings_->setValue(QStringLiteral("terminal/colors"), colors->currentData());
        for (TerminalView* terminal : findChildren<TerminalView*>()) configureTerminal(terminal);
    });
    auto* colorRow = new QHBoxLayout;
    colorRow->addWidget(new QLabel(tr("Colors:")));
    colorRow->addWidget(colors);
    colorRow->addStretch();
    static_cast<QBoxLayout*>(sshFont->layout())->addLayout(colorRow);

    auto* viewsBox = new QGroupBox(tr("Views"));
    auto* viewList = new QListWidget;
    viewList->setDragDropMode(QAbstractItemView::InternalMove);
    viewList->setDefaultDropAction(Qt::MoveAction);
    for (int i : viewOrder()) {
        const SidebarView& v = sidebarViews_[size_t(i)];
        auto* item = new QListWidgetItem(v.icon, v.title, viewList);
        item->setData(Qt::UserRole, v.key);
        item->setCheckState(v.shown->isChecked() ? Qt::Checked : Qt::Unchecked);
        if (!v.shown->isEnabled()) { // always there: drawn as the activity bar's menu shows it, and still moved
            item->setFlags(item->flags() & ~Qt::ItemIsUserCheckable);
            item->setData(AlwaysRole, true);
        }
    }
    viewList->setItemDelegate(new AlwaysOnDelegate(viewList));
    viewList->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff); // all rows shown: as tall as they are
    viewList->setSizeAdjustPolicy(QAbstractScrollArea::AdjustToContents);
    viewList->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    auto saveOrder = [this, viewList] {
        QStringList keys;
        for (int row = 0; row < viewList->count(); ++row) keys << viewList->item(row)->data(Qt::UserRole).toString();
        settings_->setValue(QStringLiteral("sidebar/viewOrder"), keys);
        applyViewOrder();
    };
    connect(viewList->model(), &QAbstractItemModel::rowsMoved, &dialog, saveOrder);
    connect(viewList, &QListWidget::itemChanged, &dialog, [this](QListWidgetItem* item) {
        for (const SidebarView& v : sidebarViews_)
            if (v.key == item->data(Qt::UserRole).toString() && v.shown->isEnabled()) v.shown->setChecked(item->checkState() == Qt::Checked);
    });
    auto* moveButtons = new QVBoxLayout;
    std::vector<QToolButton*> movers;
    for (const auto& [icon, tip, by] : {std::tuple{"arrow-up", tr("Move up"), -1}, std::tuple{"arrow-down", tr("Move down"), 1}}) {
        auto* button = new QToolButton;
        button->setIcon(icons::lucide(icon));
        button->setToolTip(tip);
        connect(button, &QToolButton::clicked, &dialog, [viewList, saveOrder, by] {
            const int row = viewList->currentRow(), to = row + by;
            if (row < 0 || to < 0 || to >= viewList->count()) return;
            viewList->insertItem(to, viewList->takeItem(row));
            viewList->setCurrentRow(to);
            saveOrder();
        });
        moveButtons->addWidget(button);
        movers.push_back(button);
    }
    moveButtons->addStretch();
    auto* viewRow = new QHBoxLayout;
    viewRow->addWidget(viewList, 1);
    viewRow->addLayout(moveButtons);
    auto* viewsLayout = new QVBoxLayout(viewsBox);
    auto* viewsHint = new QLabel(tr("Drag them, or move the selected one, to put them in order; untick to hide one. "
                                    "Connections and Sessions are always there."));
    viewsHint->setWordWrap(true);
    viewsLayout->addWidget(viewsHint);
    viewsLayout->addLayout(viewRow);

    auto* pages = new QListWidget;
    auto* stack = new QStackedWidget;
    auto addPage = [pages, stack](const char* icon, const QString& name, std::initializer_list<QWidget*> sections) {
        auto* page = new QWidget;
        auto* layout = new QVBoxLayout(page);
        layout->setContentsMargins(0, 0, 0, 0);
        auto* title = new QLabel(name);
        QFont big; // family follows the window font
        big.setWeight(QFont::DemiBold);
#ifdef Q_OS_MACOS
        big.setPointSizeF(QApplication::font().pointSizeF() * 1.25);
#else
        big.setPointSizeF(QApplication::font().pointSizeF() * 1.3);
#endif
        title->setFont(big);
        layout->addWidget(title);
        bool tall = false; // a section that takes the height
        for (QWidget* section : sections) {
            layout->addWidget(section);
            tall = tall || section->sizePolicy().verticalPolicy() & QSizePolicy::ExpandFlag;
        }
        if (!tall) layout->addStretch();
        stack->addWidget(page);
        new QListWidgetItem(icons::lucide(icon), name, pages);
    };
    auto* tabs = new QGroupBox(tr("Tabs"));
    auto* closeButtons = new QCheckBox(tr("A close button on each tab"));
    closeButtons->setToolTip(tr("Without it a session ends from the menu or the toolbar (Disconnect)"));
    closeButtons->setChecked(settings_->value(QStringLiteral("tabs/closeButtons"), true).toBool());
    connect(closeButtons, &QCheckBox::toggled, &dialog, [this](bool on) {
        settings_->setValue(QStringLiteral("tabs/closeButtons"), on);
        tabs_->setTabsClosable(on);
    });
    auto* reopen = new QCheckBox(tr("Open last time's tabs again at start"));
    reopen->setToolTip(tr("The saved connections that were open when Portal Mux closed; not when it is started with an address"));
    reopen->setChecked(settings_->value(QStringLiteral("session/reopenTabs"), true).toBool());
    connect(reopen, &QCheckBox::toggled, &dialog, [this](bool on) { settings_->setValue(QStringLiteral("session/reopenTabs"), on); });
    auto* tabsLayout = new QVBoxLayout(tabs);
    tabsLayout->addWidget(closeButtons);
    tabsLayout->addWidget(reopen);
    auto* connectionsBox = new QGroupBox(tr("Connections"));
    auto* online = new QCheckBox(tr("Show which hosts answer"));
    online->setToolTip(tr("A dot in the list, filled when the host answers on its port; checked every minute. "
                          "Connections through an SSH server aren't checked."));
    online->setChecked(settings_->value(QStringLiteral("connections/checkOnline"), true).toBool());
    connect(online, &QCheckBox::toggled, &dialog, [this](bool on) {
        settings_->setValue(QStringLiteral("connections/checkOnline"), on);
        checkOnline(true);
    });
    (new QVBoxLayout(connectionsBox))->addWidget(online);
    addPage("panels-top-left", tr("Layout"), {appearance, tabs, connectionsBox});
    addPage("panel-left", tr("Sidebar"), {viewsBox, sidebar});
    const int sidebarRow = pages->count() - 1;
    addPage("type", tr("Font"), {mainFont, sshFont});
    auto* sshServers = new SshServersPage(settings_);
    addPage("server", tr("SSH Servers"), {sshServers});
    const int sshRow = pages->count() - 1;
    auto* logins = new LoginsPage(settings_);
    addPage("key-round", tr("Logins"), {logins});
    const int loginsRow = pages->count() - 1;
    addPage("lock", tr("Passwords"), {secrets::page()});
    connect(pages, &QListWidget::currentRowChanged, stack, &QStackedWidget::setCurrentIndex);
    pages->setCurrentRow(page == QLatin1String("sshServers") ? sshRow
                         : page == QLatin1String("logins")   ? loginsRow
                         : page == QLatin1String("sidebar")  ? sidebarRow
                                                             : 0);

    // OK, Cancel, Apply on every platform
    auto* ok = new QPushButton(tr("OK"));
    auto* cancel = new QPushButton(tr("Cancel"));
    auto* apply = new QPushButton(tr("Apply"));
    ok->setDefault(true);
    auto* buttons = new QHBoxLayout;
    buttons->addStretch();
    for (QPushButton* b : {ok, cancel, apply}) {
        b->setMinimumWidth(80);
        buttons->addWidget(b);
    }
    auto changed = [&] { apply->setEnabled(current() != applied || sshServers->pending() || logins->pending()); };
    changed();
    // every setting the pages write passes here
    for (QObject* control : stack->findChildren<QObject*>()) {
        if (auto* slider = qobject_cast<QSlider*>(control)) connect(slider, &QSlider::valueChanged, &dialog, changed);
        if (auto* check = qobject_cast<QCheckBox*>(control)) connect(check, &QCheckBox::toggled, &dialog, changed);
        if (auto* radio = qobject_cast<QRadioButton*>(control)) connect(radio, &QRadioButton::toggled, &dialog, changed);
        if (auto* combo = qobject_cast<QComboBox*>(control)) connect(combo, &QComboBox::currentTextChanged, &dialog, changed);
        if (auto* button = qobject_cast<QPushButton*>(control)) connect(button, &QPushButton::clicked, &dialog, changed);
    }
    connect(sshServers, &SshServersPage::changed, &dialog, changed);
    connect(logins, &LoginsPage::changed, &dialog, changed);
    connect(viewList->model(), &QAbstractItemModel::rowsMoved, &dialog, changed);
    connect(viewList, &QListWidget::itemChanged, &dialog, changed);
    for (QToolButton* button : movers) connect(button, &QToolButton::clicked, &dialog, changed);
    auto commit = [&] {
        sshServers->apply();
        logins->apply();
        hyperv_->reloadServers();
#ifdef PORTAL_MUX_LIBVIRT
        kvm_->reloadServers();
#endif
        applied = current();
        changed();
        settings_->sync();
        if (settings_->status() != QSettings::NoError) // SSH servers and logins live only there
            QMessageBox::warning(&dialog, dialog.windowTitle(), tr("Could not save the settings to %1.").arg(settings_->fileName()));
    };
    connect(apply, &QPushButton::clicked, &dialog, commit);
    connect(ok, &QPushButton::clicked, &dialog, [&] {
        commit();
        dialog.accept();
    });
    connect(cancel, &QPushButton::clicked, &dialog, &QDialog::reject);
    auto* body = new QHBoxLayout;
    body->setSpacing(12);
    body->addWidget(pageRail(pages));
    body->addWidget(stack, 1);
    auto* layout = new QVBoxLayout(&dialog);
#ifdef Q_OS_MACOS
    layout->setContentsMargins(16, 16, 16, 16);
#endif
    layout->addLayout(body, 1);
    layout->addLayout(buttons);
    dialog.resize(720, 640);
    if (dialog.exec() == QDialog::Accepted || current() == applied) return;
    // Cancel, Escape or the close button
    for (const QString& group : groups) settings_->remove(group);
    settings_->remove(QStringLiteral("session/reopenTabs")); // its group also has the open tabs
    for (auto it = applied.cbegin(); it != applied.cend(); ++it) settings_->setValue(it.key(), it.value());
    applyColorScheme(settings_);
    applySidebar();
    applyViewOrder();
    const QStringList hidden = applied.value(QStringLiteral("window/hiddenViews")).toStringList();
    for (const SidebarView& v : sidebarViews_)
        if (v.shown->isEnabled()) v.shown->setChecked(!hidden.contains(v.key));
    tabs_->setTabsClosable(settings_->value(QStringLiteral("tabs/closeButtons"), true).toBool());
    QFont font = look::systemFont(QFontDatabase::GeneralFont);
    if (const QString saved = settings_->value(QStringLiteral("font/main")).toString(); !saved.isEmpty()) font.fromString(saved);
    QApplication::setFont(font);
    for (TerminalView* terminal : findChildren<TerminalView*>()) configureTerminal(terminal);
    checkOnline(true);
}

QString MainWindow::dropGroup(QPoint at, bool* ok) const
{
    const QTreeWidgetItem* item = tree_->itemAt(at);
    const QTreeWidgetItem* group = item && item->data(0, IdRole).toString().isEmpty() ? item : item ? item->parent() : nullptr;
    *ok = !group || !group->data(0, ReadOnlyRole).toBool(); // empty space: out of any group
    return group ? group->text(0) : QString();
}

bool MainWindow::eventFilter(QObject* watched, QEvent* event)
{
    if (tree_ && watched == tree_->viewport() && (event->type() == QEvent::DragMove || event->type() == QEvent::Drop)) {
        auto* drop = static_cast<QDropEvent*>(event);
        const Connection* c = drop->source() == tree_ ? store_.find(selectedId()) : nullptr;
        bool ok = false;
        const QString group = c ? dropGroup(drop->position().toPoint(), &ok) : QString();
        if (!ok || group == QString::fromStdString(c->group)) {
            drop->ignore();
            return true;
        }
        drop->setDropAction(event->type() == QEvent::Drop ? Qt::IgnoreAction : Qt::MoveAction); // the view would remove the row itself
        drop->accept();
        if (event->type() == QEvent::Drop) {
            QTimer::singleShot(0, this, [this, id = c->id, group] { moveToGroup(id, group); }); // not while the view handles the drop
        }
        return true;
    }
    if (active_ && watched == active_->viewport() && (event->type() == QEvent::DragMove || event->type() == QEvent::Drop)) {
        auto* drop = static_cast<QDropEvent*>(event);
        const QPoint at = drop->position().toPoint();
        QTreeWidgetItem* from = drop->source() == active_ ? active_->currentItem() : nullptr;
        QTreeWidgetItem* to = active_->itemAt(at);
        if (!from || !to || to == from || to->parent() != from->parent() || !from->data(0, IdRole).isValid() || !to->data(0, IdRole).isValid()) {
            drop->ignore();
            return true;
        }
        if (event->type() == QEvent::DragMove) return false; // the view shows where it goes
        const QTreeWidgetItem* group = from->parent();
        std::vector<int> places; // its tabs, before its detached windows
        for (int j = 0; j < group->childCount() && group->child(j)->data(0, IdRole).isValid(); ++j) places.push_back(group->child(j)->data(0, IdRole).toInt());
        const int p = group->indexOfChild(from), t = group->indexOfChild(to);
        const int q = t + (at.y() >= active_->visualItemRect(to).center().y()) - (p < t);
        drop->setDropAction(Qt::IgnoreAction); // the view would move the row itself
        drop->accept();
        QTimer::singleShot(0, this, [this, places, p, q] { // not while the view handles the drop
            for (int k = p; k != q; k += q > p ? 1 : -1) swapTabs(tabs_->tabBar(), places[k], places[k + (q > p ? 1 : -1)]);
        });
        return true;
    }
    // set before the window has its size: QSplitter would spread it
    if (watched == splitter_ && event->type() == QEvent::Resize && sidebarMode_ == SidebarMode::Docked &&
        views_->parentWidget() == splitter_ && !views_->isHidden())
        splitter_->setSizes({panelWidth_, std::max(0, splitter_->width() - panelWidth_ - splitter_->handleWidth())});
    if (watched == body_ && event->type() == QEvent::Paint && body_->layout()->contentsMargins().top() > 0) {
        QPainter(body_).fillRect(0, 0, body_->width(), 1, lineColor());
    }
    if (event->type() == QEvent::Paint && ((watched == views_ && sidebarMode_ == SidebarMode::Overlay) || watched == activityBar_)) {
        auto* w = static_cast<QWidget*>(watched);
        QPainter(w).fillRect(w->width() - 1, 0, 1, w->height(), lineColor());
    }
    if (watched == sessionBar_ && event->type() == QEvent::Resize && !sessionBar_->property("capsules").toBool()) {
        if (sessionBar_->toolButtonStyle() == Qt::ToolButtonTextBesideIcon) sessionBarTextWidth_ = sessionBar_->sizeHint().width();
        const auto style = sessionBar_->width() >= sessionBarTextWidth_ ? Qt::ToolButtonTextBesideIcon : Qt::ToolButtonIconOnly;
        if (style != sessionBar_->toolButtonStyle()) sessionBar_->setToolButtonStyle(style);
    }
    if (watched == filter_ && event->type() == QEvent::KeyPress) {
        const int key = static_cast<QKeyEvent*>(event)->key();
        if (key == Qt::Key_Down) {
            tree_->setFocus();
            return true;
        }
        if (key == Qt::Key_Escape && !filter_->text().isEmpty()) {
            filter_->clear();
            return true;
        }
    }
    if (sidebarMode_ == SidebarMode::Overlay) {
        const auto* w = qobject_cast<QWidget*>(watched);
        if (w == overlayGrip_ && event->type() == QEvent::MouseButtonPress) return true; // else it reaches the body: a click outside
        if (w == overlayGrip_ && event->type() == QEvent::MouseMove) {
            const auto* move = static_cast<QMouseEvent*>(event);
            if (move->buttons() & Qt::LeftButton) {
                const int x = body_->mapFrom(this, move->scenePosition().toPoint()).x() - activityBar_->width();
                panelWidth_ = std::max(views_->minimumSizeHint().width(), std::min(x, body_->width() - activityBar_->width()));
                applySidebarLayout();
            }
            return true;
        }
        const bool outside = w && w->window() == this && w != views_ && !views_->isAncestorOf(w) && w != activityBar_ &&
                             !activityBar_->isAncestorOf(w) && w != overlayGrip_;
        if ((event->type() == QEvent::MouseButtonPress && outside) ||
            (event->type() == QEvent::KeyPress && static_cast<QKeyEvent*>(event)->key() == Qt::Key_Escape && w &&
             views_->isAncestorOf(w) && w != filter_))
            setSidebar(SidebarMode::Collapsed, -1);
        if (watched == body_ && event->type() == QEvent::Resize) applySidebarLayout();
    }
    if ((watched == activityBar_ || watched == views_ || watched == body_) &&
        (event->type() == QEvent::Resize || event->type() == QEvent::Move))
        applySidebar();
    return QMainWindow::eventFilter(watched, event);
}

QString MainWindow::scrcpyServerPath()
{
    // build tree: next to the executable; installed: share/portal-mux
    const QString dir = QCoreApplication::applicationDirPath();
    for (const QString& path : {dir + QStringLiteral("/scrcpy-server"), dir + QStringLiteral("/../share/portal-mux/scrcpy-server")})
        if (QFile::exists(path)) return path;
    return dir + QStringLiteral("/scrcpy-server");
}

const Connection* MainWindow::findConnection(const std::string& id) const
{
    if (const Connection* c = store_.find(id)) return c;
    for (const Connection& c : sshConfig_)
        if (c.id == id) return &c;
    return nullptr;
}

QString MainWindow::sshConfigGroup() { return tr("SSH config"); }

void MainWindow::updateActions()
{
    const Connection* c = findConnection(selectedId());
    const QString group = selectedGroup();
    const bool saved = c && store_.find(c->id);
    connectAction_->setEnabled(c != nullptr);
    editAction_->setEnabled(c || !group.isEmpty());
    editAction_->setText(group.isEmpty() ? tr("&Edit…") : tr("&Rename Group…"));
    deleteAction_->setEnabled((saved && c->id != localTerminalId) || !group.isEmpty());
    deleteAction_->setText(group.isEmpty() ? tr("&Delete") : tr("&Delete Group"));
    moveUpAction_->setEnabled(canStep(true));
    moveDownAction_->setEnabled(canStep(false));
    moveToAction_->setEnabled(saved);
    duplicateAction_->setEnabled(saved);
    sftpAction_->setEnabled(c && c->protocol == Protocol::SSH);
}

std::string MainWindow::selectedId() const
{
    QTreeWidgetItem* item = tree_->currentItem();
    return item ? item->data(0, IdRole).toString().toStdString() : std::string();
}

bool MainWindow::saveStore()
{
    QString error;
    if (store_.save(&error)) return true;
    QMessageBox::critical(this, tr("Connections"), tr("Could not save %1: %2").arg(store_.path(), error));
    return false;
}

void MainWindow::editConnection(Connection connection)
{
    QStringList groups = groupList();
    for (const Connection& c : store_.all())
        if (!c.group.empty() && !groups.contains(QString::fromStdString(c.group))) groups << QString::fromStdString(c.group);
    groups.sort();

    ConnectionDialog dialog(connection, groups, settings_, this);
    if (dialog.exec() != QDialog::Accepted) return;
    const std::string id = store_.upsert(dialog.connection());
    if (!saveStore()) return;
    for (const auto& [key, value] : dialog.secrets())
        secrets::write(connectionSecret(id, key), value, this, [this](QString error) {
            if (!error.isEmpty())
                QMessageBox::warning(this, tr("Passwords"),
                                     tr("The password was not saved: %1\n"
                                        "You will be asked for it when connecting.")
                                         .arg(error));
        });
    rebuildTree(id);
}

static const QString groupsKey = QStringLiteral("connections/groups");

QStringList MainWindow::groupList() const
{
    QStringList list = settings_->value(groupsKey).toStringList();
    QStringList found; // named in the connection dialog, or imported
    for (const Connection& c : store_.all())
        if (const QString g = QString::fromStdString(c.group); !g.isEmpty() && !list.contains(g) && !found.contains(g)) found << g;
    if (found.isEmpty()) return list;
    std::sort(found.begin(), found.end(), [](const QString& a, const QString& b) { return a.localeAwareCompare(b) < 0; });
    list << found;
    settings_->setValue(groupsKey, list); // kept from now on, also once empty
    return list;
}

void MainWindow::nameGroup(const QString& old)
{
    bool ok = false;
    const QString name =
        QInputDialog::getText(this, old.isEmpty() ? tr("New Group") : tr("Rename Group"), tr("Name:"), QLineEdit::Normal, old, &ok).trimmed();
    if (!ok || name.isEmpty() || name == old) return;
    QStringList list = groupList();
    if (list.contains(name)) {
        QMessageBox::information(this, windowTitle(), tr("There is a group named \"%1\" already.").arg(name));
        return;
    }
    if (old.isEmpty()) {
        list << name;
    } else {
        const std::vector<Connection> all = store_.all();
        for (Connection c : all)
            if (c.group == old.toStdString()) {
                c.group = name.toStdString();
                store_.upsert(std::move(c));
            }
        if (!saveStore()) return;
        list.replace(list.indexOf(old), name);
        const GroupDefaults defaults = groupDefaults(settings_, old);
        setGroupDefaults(settings_, old, {});
        setGroupDefaults(settings_, name, defaults);
    }
    settings_->setValue(groupsKey, list);
    rebuildTree({}, name);
}

void MainWindow::deleteGroup(const QString& group)
{
    std::vector<std::string> inside;
    for (const Connection& c : store_.all())
        if (c.group == group.toStdString()) inside.push_back(c.id);
    if (!inside.empty() &&
        !prompts::confirm(this, tr("Delete Group"),
                          inside.size() == 1 ? tr("Delete the group \"%1\" and its connection?").arg(group)
                                             : tr("Delete the group \"%1\" and its %2 connections?").arg(group).arg(inside.size()),
                          tr("&Delete")))
        return;
    std::vector<std::pair<std::string, std::vector<std::string>>> secretsOf; // removed once the store is saved
    for (const std::string& id : inside) {
        Connection c = *store_.find(id);
        if (id == localTerminalId) { // never deleted: out of the group
            c.group.clear();
            store_.upsert(std::move(c));
            continue;
        }
        secretsOf.emplace_back(id, secretKeys(c.protocol));
        store_.remove(id);
    }
    if (!inside.empty() && !saveStore()) return;
    for (const auto& [id, keys] : secretsOf)
        for (const std::string& key : keys) secrets::remove(connectionSecret(id, key));
    QStringList list = groupList();
    list.removeAll(group);
    settings_->setValue(groupsKey, list);
    setGroupDefaults(settings_, group, {});
    rebuildTree();
}

QString MainWindow::selectedGroup() const
{
    const QTreeWidgetItem* item = tree_->currentItem();
    return item && item->data(0, FoldRole).toString().startsWith(QLatin1String("group:")) ? item->text(0) : QString();
}

std::string MainWindow::neighbourOf(const std::string& id, bool up) const
{
    const Connection* c = store_.find(id);
    if (!c) return {};
    std::string before;
    bool passed = false;
    for (const Connection& other : store_.all()) {
        if (other.group != c->group) continue;
        if (passed) return other.id;
        if (other.id == id) {
            if (up) return before;
            passed = true;
        }
        before = other.id;
    }
    return {};
}

bool MainWindow::canStep(bool up) const
{
    if (const QString group = selectedGroup(); !group.isEmpty()) {
        const QStringList list = groupList();
        const int to = int(list.indexOf(group)) + (up ? -1 : 1);
        return list.contains(group) && to >= 0 && to < list.size();
    }
    return !neighbourOf(selectedId(), up).empty();
}

void MainWindow::stepSelected(bool up)
{
    if (const QString group = selectedGroup(); !group.isEmpty()) {
        if (!canStep(up)) return;
        QStringList list = groupList();
        const int at = int(list.indexOf(group));
        list.swapItemsAt(at, at + (up ? -1 : 1));
        settings_->setValue(groupsKey, list);
        return rebuildTree({}, group);
    }
    const std::string id = selectedId(), other = neighbourOf(id, up);
    if (other.empty()) return;
    store_.swap(id, other);
    if (saveStore()) rebuildTree(id);
}

void MainWindow::moveToGroup(const std::string& id, const QString& group)
{
    const Connection* c = store_.find(id);
    if (!c || c->group == group.toStdString()) return;
    Connection moved = *c;
    moved.group = group.toStdString();
    store_.upsert(std::move(moved));
    store_.moveToEnd(id);
    if (saveStore()) rebuildTree(id);
}

void MainWindow::editGroup(const QString& group)
{
    QDialog dialog(this);
    dialog.setWindowTitle(tr("Group Settings"));
    GroupDefaults defaults = groupDefaults(settings_, group);
    auto* login = new QComboBox;
    login->setMinimumContentsLength(24);
    std::function<void(const QString&)> fillLogins = [&](const QString& select) {
        login->clear();
        login->addItem(tr("None"), QString());
        for (const Login& l : loadLogins(settings_)) {
            login->addItem(icons::lucide("key-round"), l.name, l.id);
            login->setItemData(login->count() - 1, l.summary(), Qt::ToolTipRole);
        }
        if (!select.isEmpty() && login->findData(select) < 0) login->addItem(tr("A removed login"), select);
        offerNewLogin(login, fillLogins);
        login->setCurrentIndex(std::max(0, login->findData(select)));
    };
    fillLogins(defaults.login);
    auto* server = new QComboBox;
    server->setMinimumContentsLength(24);
    std::function<void(const QString&)> fillServers = [&](const QString& select) {
        server->clear();
        server->addItem(tr("None: connect directly"), QString());
        for (const SshServer& s : loadSshServers(settings_)) {
            server->addItem(icons::lucide("server"), s.name, s.id);
            server->setItemData(server->count() - 1, s.summary(), Qt::ToolTipRole);
        }
        if (!select.isEmpty() && server->findData(select) < 0) server->addItem(tr("A removed SSH server"), select);
        offerNewSshServer(server, [&](const QString& chosen, const std::vector<SshServer>&) { fillServers(chosen); });
        server->setCurrentIndex(std::max(0, server->findData(select)));
    };
    fillServers(defaults.sshServer);
    std::vector<std::string> members;
    for (const Connection& c : store_.all())
        if (QString::fromStdString(c.group) == group) members.push_back(c.id);
    auto* note = new QLabel(tr("Connections in \"%1\" use these where their Login or SSH server says \"As the group\"; "
                               "new connections in the group start that way.").arg(group));
    note->setWordWrap(true);
    auto* useAll = new QCheckBox(tr("Switch its %n connection(s) to \"As the group\"", "", int(members.size())));
    useAll->setToolTip(tr("For the login and the SSH server chosen here; a connection's own user name and password stay saved"));
    useAll->setVisible(!members.empty());
    auto* form = new QFormLayout;
    form->addRow(tr("&Login:"), login);
    form->addRow(tr("&SSH server:"), server);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    auto* layout = new QVBoxLayout(&dialog);
    layout->addWidget(note);
    layout->addLayout(form);
    layout->addWidget(useAll);
    layout->addWidget(buttons);
    if (dialog.exec() != QDialog::Accepted) return;
    defaults = {login->currentData().toString(), server->currentData().toString()};
    setGroupDefaults(settings_, group, defaults);
    if (!useAll->isChecked()) return;
    for (const std::string& id : members) {
        Connection c = *store_.find(id);
        if (!defaults.login.isEmpty() && rdc::findProperty(c.protocol, "login")) c.options["login"] = fromGroup;
        if (!defaults.sshServer.isEmpty())
            for (const char* key : {"tunnel", "jumpHost"})
                if (rdc::findProperty(c.protocol, key)) c.options[key] = fromGroup;
        store_.upsert(std::move(c));
    }
    saveStore();
}

void MainWindow::importFromKrdc()
{
    const QString bookmarksPath = QStandardPaths::locate(QStandardPaths::GenericDataLocation, QStringLiteral("krdc/bookmarks.xml"));
    if (bookmarksPath.isEmpty()) {
        QMessageBox::information(this, tr("Import from KRDC"), tr("No KRDC bookmarks were found."));
        return;
    }
    QFile bookmarks(bookmarksPath), config(QStandardPaths::locate(QStandardPaths::GenericConfigLocation, QStringLiteral("krdcrc")));
    if (!bookmarks.open(QIODevice::ReadOnly)) {
        QMessageBox::warning(this, tr("Import from KRDC"), tr("Could not read %1: %2").arg(bookmarksPath, bookmarks.errorString()));
        return;
    }
    (void)config.open(QIODevice::ReadOnly); // optional: without it, default bookmark settings

    importConnections(tr("Import from KRDC"), importKrdc(bookmarks.readAll(), config.readAll()),
                      tr("Passwords stay in KWallet: enter them with Edit, or when asked while connecting."));
}

void MainWindow::importConnections(const QString& title, std::vector<Connection> found, const QString& note, bool exact)
{
    auto same = [](const Connection& a, const Connection& b) {
        return a.protocol == b.protocol && a.effectivePort() == b.effectivePort() &&
               QString::fromStdString(a.host).compare(QString::fromStdString(b.host), Qt::CaseInsensitive) == 0 &&
               QString::fromStdString(a.username).compare(QString::fromStdString(b.username), Qt::CaseInsensitive) == 0;
    };
    int added = 0, existing = 0;
    std::string last;
    for (Connection& c : found) {
        if ((!c.id.empty() && store_.find(c.id)) ||
            (!exact && std::any_of(store_.all().begin(), store_.all().end(), [&](const Connection& o) { return same(o, c); }))) {
            ++existing;
            continue;
        }
        last = store_.upsert(std::move(c));
        ++added;
    }
    if (added && !saveStore()) return;
    rebuildTree(last);
    QString text = found.empty() ? tr("No connections were found.") : tr("Imported %n connection(s).", "", added);
    if (existing) text += QLatin1Char(' ') + tr("%n already existed and were skipped.", "", existing);
    if (added && !note.isEmpty()) text += QLatin1Char(' ') + note;
    QMessageBox::information(this, title, text);
}

void MainWindow::importFromApp(const QString& app)
{
    const QString title = tr("Import from %1").arg(app);
    std::vector<Connection> found;
    auto read = [](const QString& path) {
        QFile file(path);
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
    };
    if (app == QLatin1String("Remmina")) {
        const QString dir = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) + QStringLiteral("/remmina");
        for (const QFileInfo& f : QDir(dir).entryInfoList({QStringLiteral("*.remmina")}, QDir::Files))
            for (Connection& c : importRemmina(read(f.filePath()))) found.push_back(std::move(c));
    } else if (app == QLatin1String("PuTTY")) {
#ifdef Q_OS_WIN
        QSettings registry(QStringLiteral("HKEY_CURRENT_USER\\Software\\SimonTatham\\PuTTY\\Sessions"), QSettings::NativeFormat);
        for (const QString& name : registry.childGroups()) {
            registry.beginGroup(name);
            QByteArray text;
            for (const QString& key : registry.childKeys()) text += key.toUtf8() + '=' + registry.value(key).toString().toUtf8() + '\n';
            registry.endGroup();
            for (Connection& c : importPutty(name, text)) found.push_back(std::move(c));
        }
#else
        for (const QFileInfo& f : QDir(QDir::homePath() + QStringLiteral("/.putty/sessions")).entryInfoList(QDir::Files))
            for (Connection& c : importPutty(f.fileName(), read(f.filePath()))) found.push_back(std::move(c));
#endif
    } else { // the user picks the file
        const bool moba = app == QLatin1String("MobaXterm");
#ifdef Q_OS_WIN
        const QString start = qEnvironmentVariable("APPDATA") + (moba ? QStringLiteral("/MobaXterm") : QStringLiteral("/mRemoteNG"));
#else
        const QString start = QDir::homePath();
#endif
        const QString path = QFileDialog::getOpenFileName(this, title, start,
                                                          moba ? tr("MobaXterm sessions (*.mxtsessions *.ini);;All files (*)")
                                                               : tr("mRemoteNG connections (*.xml);;All files (*)"));
        if (path.isEmpty()) return;
        QString error;
        found = moba ? importMobaXterm(read(path)) : importMremoteng(read(path), &error);
        if (!error.isEmpty()) {
            QMessageBox::warning(this, title, error);
            return;
        }
    }
    importConnections(title, std::move(found), tr("Passwords aren't imported: enter them with Edit, or when asked while connecting."));
}

void MainWindow::exportConnections()
{
    const QString path = QFileDialog::getSaveFileName(this, tr("Export Connections"), QDir::homePath() + QStringLiteral("/portal-mux-connections.json"),
                                                      tr("Portal Mux export (*.json)"));
    if (path.isEmpty()) return;
    QJsonArray servers, logins, groups;
    for (const SshServer& s : loadSshServers(settings_))
        servers.append(QJsonObject{{QStringLiteral("id"), s.id}, {QStringLiteral("name"), s.name}, {QStringLiteral("host"), s.host},
                                   {QStringLiteral("user"), s.user}, {QStringLiteral("auth"), s.auth}, {QStringLiteral("keyFile"), s.keyFile}});
    for (const Login& l : loadLogins(settings_))
        logins.append(QJsonObject{{QStringLiteral("id"), l.id}, {QStringLiteral("name"), l.name}, {QStringLiteral("user"), l.user},
                                  {QStringLiteral("domain"), l.domain}});
    for (const auto& [group, d] : allGroupDefaults(settings_))
        groups.append(QJsonObject{{QStringLiteral("group"), group}, {QStringLiteral("login"), d.login}, {QStringLiteral("sshServer"), d.sshServer}});
    QJsonObject root{{QStringLiteral("version"), 1},       {QStringLiteral("connections"), ConnectionStore::toJson(store_.all())},
                     {QStringLiteral("sshServers"), servers}, {QStringLiteral("logins"), logins},
                     {QStringLiteral("groupDefaults"), groups}, {QStringLiteral("groups"), QJsonArray::fromStringList(groupList())}};
    const QString title = tr("Export Connections");
    auto write = [this, path, title](const QJsonObject& root) {
        QSaveFile file(path);
        if (!file.open(QIODevice::WriteOnly) || file.write(QJsonDocument(root).toJson()) < 0 || !file.commit()) {
            QMessageBox::warning(this, title, tr("Could not write %1: %2").arg(path, file.errorString()));
            return;
        }
        QMessageBox::information(this, title,
                                 tr("Saved %n connection(s) with the SSH servers, logins and group settings to %1.", "", int(store_.all().size())).arg(path) +
                                     QLatin1Char(' ') + (root.contains(QStringLiteral("passwords")) ? tr("The saved passwords are in it, sealed with the passphrase.")
                                                                                                   : tr("Passwords aren't in it.")));
    };
    QString passphrase;
    for (;;) { // empty: without passwords
        bool ok = false;
        passphrase = QInputDialog::getText(this, title, tr("A passphrase seals the saved passwords into the file; it is asked for at import.\n"
                                                           "Leave it empty to export without passwords."),
                                           QLineEdit::Password, {}, &ok);
        if (!ok) return;
        if (passphrase.isEmpty()) break;
        const QString again = QInputDialog::getText(this, title, tr("The passphrase again:"), QLineEdit::Password, {}, &ok);
        if (!ok) return;
        if (again == passphrase) break;
        QMessageBox::warning(this, title, tr("The two passphrases differ."));
    }
    if (passphrase.isEmpty()) return write(root);
    secrets::exportSealed(this, passphrase, [this, root, write, title](QJsonObject sealed, QString error) mutable {
        if (!error.isEmpty()) return void(QMessageBox::warning(this, title, error));
        root[QStringLiteral("passwords")] = sealed;
        write(root);
    });
}

void MainWindow::importExport()
{
    const QString title = tr("Import a Portal Mux Export");
    const QString path = QFileDialog::getOpenFileName(this, title, QDir::homePath(), tr("Portal Mux export (*.json);;All files (*)"));
    if (path.isEmpty()) return;
    QFile file(path);
    QJsonParseError parseError{};
    const QJsonObject root = file.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(file.readAll(), &parseError).object() : QJsonObject();
    if (!root.value(QStringLiteral("connections")).isArray()) {
        QMessageBox::warning(this, title, tr("%1 is not a Portal Mux export.").arg(path));
        return;
    }
    auto text = [](const QJsonObject& o, const char* key) { return o.value(QLatin1String(key)).toString(); };
    std::vector<SshServer> servers = loadSshServers(settings_);
    for (const QJsonValue& v : root.value(QStringLiteral("sshServers")).toArray()) {
        const QJsonObject o = v.toObject();
        if (text(o, "id").isEmpty() || std::any_of(servers.begin(), servers.end(), [&](const SshServer& s) { return s.id == text(o, "id"); })) continue;
        SshServer s;
        s.id = text(o, "id");
        s.name = text(o, "name");
        s.host = text(o, "host");
        s.user = text(o, "user");
        s.auth = text(o, "auth").isEmpty() ? s.auth : text(o, "auth");
        s.keyFile = text(o, "keyFile");
        servers.push_back(s);
    }
    saveSshServers(settings_, servers);
    std::vector<Login> logins = loadLogins(settings_);
    for (const QJsonValue& v : root.value(QStringLiteral("logins")).toArray()) {
        const QJsonObject o = v.toObject();
        if (text(o, "id").isEmpty() || std::any_of(logins.begin(), logins.end(), [&](const Login& l) { return l.id == text(o, "id"); })) continue;
        logins.push_back({text(o, "id"), text(o, "name"), text(o, "user"), text(o, "domain")});
    }
    saveLogins(settings_, logins);
    QStringList groups = groupList();
    for (const QJsonValue& v : root.value(QStringLiteral("groups")).toArray())
        if (!v.toString().isEmpty() && !groups.contains(v.toString())) groups << v.toString();
    settings_->setValue(groupsKey, groups);
    for (const QJsonValue& v : root.value(QStringLiteral("groupDefaults")).toArray()) {
        const QJsonObject o = v.toObject();
        const GroupDefaults mine = groupDefaults(settings_, text(o, "group"));
        if (mine.login.isEmpty() && mine.sshServer.isEmpty()) setGroupDefaults(settings_, text(o, "group"), {text(o, "login"), text(o, "sshServer")});
    }
    std::vector<Connection> imported = ConnectionStore::fromJson(root.value(QStringLiteral("connections")).toArray());
    QStringList running; // someone else's file: its shell commands would run here on the first double-click
    for (const Connection& c : imported)
        if (!c.option("preCommand").empty() || !c.option("postCommand").empty() || (c.protocol == Protocol::Local && !c.option("command").empty()))
            running << QString::fromStdString(c.name);
    if (!running.isEmpty() &&
        QMessageBox::question(this, title,
                              tr("These connections run commands on this computer when they open or close:\n%1\n\nKeep their commands?").arg(running.join(u'\n')),
                              QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)
        for (Connection& c : imported)
            for (const char* key : {"preCommand", "postCommand", c.protocol == Protocol::Local ? "command" : "preCommand"}) c.options.erase(key);
    const QJsonObject sealed = root.value(QStringLiteral("passwords")).toObject();
    importConnections(title, std::move(imported),
                      sealed.isEmpty() ? tr("Passwords aren't in this export: enter them with Edit, or when asked while connecting.") : QString(), true);
    while (!sealed.isEmpty()) { // after the connections: their ids are the passwords' names
        bool ok = false;
        const QString passphrase = QInputDialog::getText(this, title, tr("The export has saved passwords. Its passphrase:"), QLineEdit::Password, {}, &ok);
        if (!ok) return;
        if (secrets::importSealed(sealed, passphrase, this, [this, title](int added, QString error) {
                if (!error.isEmpty()) QMessageBox::warning(this, title, error);
                else QMessageBox::information(this, title, tr("Added %n saved password(s); ones saved here already were kept.", "", added));
            }))
            return;
        QMessageBox::warning(this, title, tr("Wrong passphrase."));
    }
}

void MainWindow::duplicateSelected()
{
    const Connection* found = store_.find(selectedId());
    if (!found) return;
    Connection copy = *found;
    const std::string from = copy.id;
    const std::vector<std::string> keys = secretKeys(copy.protocol);
    copy.id.clear();
    copy.name = tr("%1 (copy)").arg(QString::fromStdString(copy.name)).toStdString();
    const std::string id = store_.upsert(std::move(copy)); // found dangles from here on
    if (!saveStore()) return;
    for (const std::string& key : keys)
        if (secrets::saved(connectionSecret(from, key)))
            secrets::read(connectionSecret(from, key), this, [this, to = connectionSecret(id, key)](QString value) {
                if (!value.isEmpty()) secrets::write(to, value, this, [](QString) {});
            });
    rebuildTree(id);
}

void MainWindow::deleteSelected()
{
    if (const QString group = selectedGroup(); !group.isEmpty()) return deleteGroup(group);
    const Connection* c = store_.find(selectedId());
    if (!c || c->id == localTerminalId) return;
    if (!prompts::confirm(this, tr("Delete Connection"), tr("Delete \"%1\"?").arg(QString::fromStdString(c->name)), tr("&Delete"))) return;
    const std::string id = c->id;
    const std::vector<std::string> keys = secretKeys(c->protocol);
    store_.remove(id); // c dangles from here on
    if (saveStore())
        for (const std::string& key : keys) secrets::remove(connectionSecret(id, key));
    rebuildTree();
}

bool MainWindow::serversKnown(const Connection& connection)
{
    std::string unused;
    const Connection c = withDefaults(settings_, connection, &unused);
    for (const char* key : {"tunnel", "jumpHost"}) {
        const QString id = QString::fromStdString(c.option(key));
        if (QUuid::fromString(id).isNull() || findSshServer(settings_, id)) continue;
        QMessageBox::warning(this, tr("SSH Servers"), tr("This connection's SSH server was removed in Settings. Choose another with Edit."));
        return false;
    }
    return true;
}

void MainWindow::connectTo(const std::string& id)
{
    const Connection* found = findConnection(id);
    if (!found) return;
    QStringList recent = settings_->value(QStringLiteral("connections/recent")).toStringList();
    recent.removeAll(QString::fromStdString(id));
    recent.prepend(QString::fromStdString(id));
    settings_->setValue(QStringLiteral("connections/recent"), recent.mid(0, 10));
    if (found->protocol == Protocol::RDP) // RDP: a second session would log the first out, also from a detached window
        for (QScrollArea* page : findChildren<QScrollArea*>())
            if (page->property("connectionId") == QString::fromStdString(id)) {
                showPage(page);
                page->widget()->setFocus();
                return;
            }
    if (!serversKnown(*found)) return;
    readSecrets(this, settings_, *found, [this](Connection c) { startSession(c); });
}

bool MainWindow::openAddress(const QString& text, Protocol fallback)
{
    const QUrl url(text.trimmed());
    const QString path = url.isLocalFile() ? url.toLocalFile() : text.trimmed(); // file managers hand over file:// URLs
    const QFileInfo file(path);
    static const QStringList suffixes{QStringLiteral("rdp"), QStringLiteral("vnc"), QStringLiteral("tigervnc")};
    QString error;
    const std::optional<Connection> c = url.isLocalFile() || (file.isFile() && suffixes.contains(file.suffix().toLower()))
                                            ? connectionFromFile(path, &error)
                                            : connectionFromAddress(text, fallback, &error);
    if (!c) {
        QMessageBox::warning(this, tr("Connect"), error);
        return false;
    }
    startSession(*c);
    return true;
}

void MainWindow::startSession(const Connection& c)
{
    runPreCommand(c, [this, c] { wakeHost(c, [this, c] { openSession(c); }); });
}

void MainWindow::runPreCommand(const Connection& c, std::function<void()> next)
{
    const QString command = QString::fromStdString(c.option("preCommand"));
    if (command.isEmpty()) return next();
    auto* process = new QProcess(this);
    setShellCommand(*process, command);
    process->setProcessEnvironment(commandEnvironment(c));
    auto* progress = new QProgressDialog(tr("Running the command before connecting to %1…").arg(QString::fromStdString(c.name)),
                                         tr("Cancel"), 0, 0, this);
    progress->setWindowTitle(tr("Connecting"));
    progress->setWindowModality(Qt::WindowModal);
    progress->setMinimumDuration(500); // counted from setValue(0)
    progress->setValue(0);
    auto done = [process, progress] {
        progress->reset(); // deleteLater() waits out the message box below
        process->disconnect(); // no finished() after a cancel
        progress->disconnect();
        process->deleteLater();
        progress->deleteLater();
    };
    connect(progress, &QProgressDialog::canceled, this, done);
    connect(process, &QProcess::finished, this, [this, process, done, next](int code, QProcess::ExitStatus status) {
        done();
        if (status == QProcess::NormalExit && code == 0) return next();
        QString text = status == QProcess::NormalExit ? tr("The command before connecting ended with exit code %1.").arg(code)
                                                      : tr("The command before connecting crashed.");
        if (const QString output = QString::fromLocal8Bit(process->readAllStandardError()).trimmed(); !output.isEmpty())
            text += QStringLiteral("\n\n") + output.right(2000);
        if (prompts::confirm(this, tr("Command before connecting"), text + QStringLiteral("\n\n") + tr("Connect anyway?"), tr("&Connect Anyway"),
                             QStyle::SP_MessageBoxWarning))
            next();
    });
    connect(process, &QProcess::errorOccurred, this, [this, process, done](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart) return;
        done();
        QMessageBox::warning(this, tr("Command before connecting"), tr("The command could not be started: %1").arg(process->errorString()));
    });
    process->start();
}

void MainWindow::wakeHost(const Connection& c, std::function<void()> next)
{
    const QString mac = QString::fromStdString(c.option("wakeOnLan"));
    if (mac.isEmpty()) return next();
    const QByteArray packet = magicPacket(mac);
    if (packet.isEmpty()) {
        QMessageBox::warning(this, tr("Wake-on-LAN"), tr("\"%1\" is not a MAC address; connecting without waking the computer.").arg(mac));
        return next();
    }
    // shortcut: local-network broadcast only, use a subnet broadcast behind a router
    auto wake = [packet] { QUdpSocket().writeDatagram(packet, QHostAddress::Broadcast, 9); };
    wake();
    if (!c.option("tunnel").empty()) return next(); // tunnel: its state can't be seen from here
    auto* progress = new QProgressDialog(tr("Waking up %1…").arg(QString::fromStdString(c.name)), tr("Cancel"), 0, 120, this);
    progress->setWindowTitle(tr("Wake-on-LAN"));
    auto* seconds = new QProgressBar;
    seconds->setFormat(tr("%v s of %m s"));
    progress->setBar(seconds);
    progress->setRange(0, 120);
    progress->setWindowModality(Qt::WindowModal);
    progress->setAutoClose(false);
    progress->setAutoReset(false);
    auto* socket = new QTcpSocket(progress);
    auto* timer = new QTimer(progress);
    progress->setMinimumDuration(1500);
    progress->setValue(0);
    auto finish = [progress, socket, timer, next] {
        timer->stop();
        progress->reset();
        progress->hide();
        socket->disconnect();
        progress->disconnect();
        progress->deleteLater();
        next();
    };
    auto knock = [socket, wake, host = QString::fromStdString(c.host), port = quint16(c.effectivePort())] {
        wake(); // a packet can get lost
        socket->abort();
        socket->connectToHost(host, port);
    };
    const auto started = std::chrono::steady_clock::now();
    connect(socket, &QTcpSocket::connected, progress, finish);
    connect(timer, &QTimer::timeout, progress, [progress, finish, knock, started] {
        const auto waited = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - started).count();
        if (waited >= 120) return finish();
        knock();
        progress->setValue(int(waited));
    });
    connect(progress, &QProgressDialog::canceled, progress, &QObject::deleteLater);
    timer->start(3000);
    knock();
}

void MainWindow::openSession(const Connection& c, QWidget* replace, QWidget* beside, Qt::Orientation orientation)
{
    int at = -1;
    SplitView* split = splitOf(replace ? replace : beside); // a reconnect or a new terminal there
    auto* detached = replace && !split ? dynamic_cast<DetachedWindow*>(replace->window()) : nullptr;
    if (replace && split) replace->deleteLater();
    else if (detached) { // its window stays, with the new one
        disconnect(replace, &QObject::destroyed, detached, nullptr);
        detached->takeCentralWidget();
        replace->deleteLater();
    } else if (replace) {
        at = tabs_->indexOf(replace);
        tabs_->removeTab(at);
        replace->deleteLater();
    }
    const QPointer<QWidget> shown = tabs_->currentWidget();
    auto intoWindow = [this, detached, shown](QWidget* page) { // added as a tab first: as every new session
        if (!detached) return;
        tabs_->removeTab(tabs_->indexOf(page));
        if (const int i = tabs_->indexOf(shown); i >= 0) tabs_->setCurrentIndex(i);
        detached->setCentralWidget(page);
        page->show();
        connect(page, &QObject::destroyed, detached, &QObject::deleteLater);
        updateActiveList();
    };
    // runs once the tab closes, unless a reconnect replaced it; a split's tab keeps it through reconnects
    auto armed = std::make_shared<bool>(true);
    auto runPostCommand = [this, &c, armed](QWidget* page) {
        const QString command = QString::fromStdString(c.option("postCommand"));
        if (command.isEmpty()) return;
        connect(page, &QObject::destroyed, [command, env = commandEnvironment(c), armed] { // no receiver: also runs when the app quits
            if (!*armed) return;
            QProcess process;
            setShellCommand(process, command);
            process.setProcessEnvironment(env);
            process.startDetached();
        });
    };
    const QString name = QString::fromStdString(c.name);

    if (c.protocol == Protocol::SSH || c.protocol == Protocol::Local || c.protocol == Protocol::Telnet || c.protocol == Protocol::Serial ||
        c.protocol == Protocol::Container) {
        const bool local = c.protocol == Protocol::Local;
        const QString address = local ? (c.option("shell").empty() ? tr("this computer")
                                                                   : tr("this computer · %1").arg(QFileInfo(QString::fromStdString(c.option("shell"))).fileName()))
                                : c.protocol == Protocol::Container ? QStringLiteral("%1 · %2").arg(QString::fromStdString(c.option("tool")), QString::fromStdString(c.host))
                                : c.protocol == Protocol::Serial ? QStringLiteral("%1 · %2 baud").arg(QString::fromStdString(c.host)).arg(c.number("baud"))
                                : QString::fromStdString(c.username.empty() ? c.host : c.username + "@" + c.host) +
                                      (c.port > 0 ? QStringLiteral(":%1").arg(c.port) : QString());
        TerminalView* terminal;
        const bool inSplit = split;
        if (split) { // in the tab it splits
            terminal = createTerminal(c, address);
            if (replace) split->replace(replace, terminal);
            else split->split(beside, terminal, orientation);
        } else if (local || c.protocol == Protocol::SSH || c.protocol == Protocol::Container) { // can be split later
            terminal = createTerminal(c, address);
            split = new SplitView(terminal);
            for (const char* p : {"protocol", "address"}) split->setProperty(p, terminal->property(p));
            split->setProperty("connectionId", QString::fromStdString(c.id));
            connect(split, &SplitView::emptied, split, &QObject::deleteLater);
            auto headers = [split] {
                for (auto* t : split->findChildren<TerminalView*>()) t->setHeader(split->count() > 1, t == split->current());
            };
            connect(split, &SplitView::pagesChanged, split, headers);
            connect(split, &SplitView::currentChanged, split, headers);
            headers();
            connect(split, &SplitView::currentChanged, split, [split] { // what the other pane's shell changed there
                if (auto* t = qobject_cast<TerminalView*>(split->current()); t && t->sidePanelShown())
                    if (auto* files = qobject_cast<SftpView*>(t->sidePanel())) files->refreshFollowing();
            });
            connect(split, &SplitView::currentChanged, this, [this] {
                updateSessionActions();
                updateStatusInfo();
                status_->clearMessage(); // it was about the other one, which may be gone
            });
            addSessionTab(split, name, local ? tr("This computer") : QString::fromStdString(c.host), at);
            intoWindow(split);
        } else {
            terminal = createTerminal(c, address);
            addSessionTab(terminal, name, QString::fromStdString(c.host), at);
            intoWindow(terminal);
        }
        if (!inSplit) runPostCommand(split ? static_cast<QWidget*>(split) : terminal);
        if (const QString commands = QString::fromStdString(c.option("loginCommands")).trimmed();
            !commands.isEmpty() && c.option("command").empty() && (local || c.protocol == Protocol::SSH || c.protocol == Protocol::Container)) {
            auto once = std::make_shared<QMetaObject::Connection>();
            *once = connect(terminal, &TerminalView::stateChanged, terminal, [terminal, commands, once](SessionState s) {
                if (s != SessionState::Connected) return;
                QObject::disconnect(*once);
                terminal->paste(commands);
                terminal->typeKey(Qt::Key_Return, Qt::NoModifier, QStringLiteral("\r"));
            });
        }
        connect(terminal, &TerminalView::reconnectRequested, this, [this, terminal, c, armed] {
            if (!splitOf(terminal)) *armed = false;
            openSession(withTyped(c, terminal->typedCredentials()), terminal);
        });
        connect(terminal, &TerminalView::splitRequested, this, [this, terminal, c](Qt::Orientation o) {
            Connection again = withTyped(c, terminal->typedCredentials());
            if (again.protocol == Protocol::Local && !terminal->directory().isEmpty()) again.options["workingDir"] = terminal->directory().toStdString();
            openSession(again, nullptr, terminal, o);
        });
        terminal->setProperty("connectionId", QString::fromStdString(c.id));
        const auto* old = qobject_cast<TerminalView*>(replace);
        const bool panel = old ? old->sidePanelShown() : !beside && settings_->value(QStringLiteral("terminal/filePanel"), true).toBool(); // a split's new one without
        if (local) {
            terminal->start(std::make_unique<rdc::LocalTerminalSession>(*terminal, c));
            addFilePanel(terminal, c, panel);
        } else if (c.protocol == Protocol::Container) {
            terminal->start(std::make_unique<rdc::LocalTerminalSession>(*terminal, c));
        } else if (c.protocol != Protocol::SSH) {
            terminal->start(std::make_unique<rdc::StreamTerminalSession>(*terminal, c));
        } else {
            terminal->start(std::make_unique<rdc::SshTerminalSession>(*terminal, c, knownHostsFile()));
            addFilePanel(terminal, c, panel);
        }
        terminal->setFocus();
        updateSessionActions();
        if (auto pending = pendingLayouts_.find(c.id); !inSplit && !replace && pending != pendingLayouts_.end()) {
            QTimer::singleShot(0, terminal, [this, terminal, layout = pending->second] { splitLike(terminal, layout); });
            pendingLayouts_.erase(pending);
        }
        return;
    }
    QScrollArea* scroll = createDisplay(c);
    if (!scroll) return;
    auto* view = qobject_cast<RemoteView*>(scroll->widget());
    scroll->setProperty("connectionId", QString::fromStdString(c.id)); // connecting again shows this tab (RDP)
    addSessionTab(scroll, name, QString::fromStdString(c.host), at);
    intoWindow(scroll);
    runPostCommand(scroll);
    connect(view, &RemoteView::reconnectRequested, this, [this, scroll, view, c, armed] {
        *armed = false;
        openSession(withTyped(c, view->typedCredentials()), scroll);
    });
    connect(view, &RemoteView::changePasswordRequested, this, [this, scroll, view, c, armed] {
        *armed = false;
        Connection once = withTyped(c, view->typedCredentials());
        once.options["security"] = "tls"; // Windows' sign-in screen, which can change it; NLA would refuse the expired one
        openSession(once, scroll);
    });
    connect(view, &RemoteView::closeRequested, scroll, &QObject::deleteLater);
    view->setFocus();
    updateSessionActions(); // now that the view has its options
}

TerminalView* MainWindow::createTerminal(const Connection& c, const QString& address, const QString& protocol)
{
    const QString name = QString::fromStdString(c.name);
    auto* terminal = new TerminalView;
    terminal->setProperty("protocol", protocol.isEmpty() ? protocolLabel(c.protocol) : protocol);
    terminal->setProperty("address", address);
    connect(terminal, &TerminalView::gridChanged, this, &MainWindow::updateStatusInfo);
    connect(terminal, &TerminalView::stateChanged, this, [this, terminal, name](SessionState s) { showSessionState(terminal, name, s); });
    connect(terminal, &TerminalView::closeRequested, terminal, &QObject::deleteLater);
    terminal->setProperty("ownFont", QString::fromStdString(c.option("font")));
    terminal->setProperty("ownFontSize", c.number("fontSize"));
    terminal->setProperty("scrollback", c.number("scrollback"));
    terminal->setProperty("ownColors", QString::fromStdString(c.option("colors")));
    configureTerminal(terminal);
    connect(terminal, &TerminalView::titleChanged, this, [this, terminal, host = QString::fromStdString(c.host)](const QString& title) {
        tabs_->setTabToolTip(tabs_->indexOf(tabOf(terminal)), title.isEmpty() ? host : title);
        updateActiveList();
    });
    connect(terminal, &TerminalView::keyTyped, this, [this, terminal](int key, Qt::KeyboardModifiers m, const QString& text) {
        typeIntoOthers(terminal, [&](TerminalView* t) { t->typeKey(key, m, text); });
    });
    connect(terminal, &TerminalView::pasted, this,
            [this, terminal](const QString& text) { typeIntoOthers(terminal, [&](TerminalView* t) { t->paste(text); }); });
    connect(terminal, &TerminalView::bell, this, [this, terminal] {
        if (QWidget* tab = tabOf(terminal); tab && tabs_->currentWidget() != tab) {
            tabs_->setTabIcon(tabs_->indexOf(tab), icons::lucide("bell"));
            updateActiveList();
        }
        QApplication::alert(this); // only acts while the window is inactive
    });
    return terminal;
}

QScrollArea* MainWindow::createDisplay(const Connection& c)
{
    const QString name = QString::fromStdString(c.name);
    auto* view = new RemoteView;
    auto* scroll = new QScrollArea;
    scroll->setBackgroundRole(QPalette::Shadow);
    scroll->setWidget(view);
    scroll->setAlignment(Qt::AlignCenter);
    scroll->setProperty("protocol", protocolLabel(c.protocol));
    scroll->setProperty("address", !c.option("address").empty() ? QString::fromStdString(c.option("address")) // set by a manager
                                   : c.protocol == Protocol::Android && c.host.empty()
                                       ? tr("the only device")
                                       : QString::fromStdString(c.host) + (c.protocol == Protocol::Android ? QString()
                                                                                                           : QStringLiteral(":%1").arg(c.effectivePort())));
    connect(view, &RemoteView::infoChanged, this, &MainWindow::updateStatusInfo);
    connect(view, &RemoteView::stateChanged, this, [this, scroll, name](SessionState s) { showSessionState(scroll, name, s); });
    connect(view, &RemoteView::message, status_, [this](const QString& text, int timeoutMs) {
        text.isEmpty() ? status_->clearMessage() : status_->showMessage(text, timeoutMs);
    });
    view->setWindowShortcuts(fullScreenAction_->shortcuts() + paletteAction_->shortcuts());
    connect(view, &RemoteView::alwaysTrustChosen, this, [this, id = c.id] {
        const Connection* saved = store_.find(id);
        if (!saved) return;
        Connection updated = *saved;
        updated.options["alwaysTrust"] = "true";
        store_.upsert(std::move(updated));
        saveStore();
    });

    RemoteView::Options options;
    const std::string mode = c.option("scaling");
    options.mode = mode == "scale" ? RemoteView::Options::Mode::Scale
                 : mode == "none"  ? RemoteView::Options::Mode::None
                                   : RemoteView::Options::Mode::Resize;
    options.viewOnly = c.flag("viewOnly");
    options.clipboard = c.flag("clipboard");
    const bool fixed = c.protocol == Protocol::RDP && mode != "resize" && c.number("width") > 0 && c.number("height") > 0;
    if (fixed) options.desktopSize = QSize(c.number("width"), c.number("height"));
    options.fitRemote = !fixed && (c.protocol == Protocol::RDP || c.protocol == Protocol::VNC || c.protocol == Protocol::SPICE);
    if (c.protocol != Protocol::RDP) // RDP always needs a size; others keep the server's
        options.sendInitialSize = options.followsTab() || c.protocol == Protocol::Moonlight;

    Connection target = c;
    if (c.protocol == Protocol::RDP && c.flag("multimon") && QGuiApplication::screens().size() > 1) {
        // each screen in device pixels; its place in the remote desktop is relative to their bounding box
        QRect box;
        std::vector<std::pair<QScreen*, QRect>> screens;
        for (QScreen* screen : QGuiApplication::screens()) {
            const qreal dpr = screen->devicePixelRatio();
            const QRect g = screen->geometry();
            screens.emplace_back(screen, QRect(QPoint(qRound(g.x() * dpr), qRound(g.y() * dpr)), (QSizeF(g.size()) * dpr).toSize()));
            box |= screens.back().second;
        }
        QStringList defs, names;
        QVariantList parts;
        for (const auto& [screen, r] : screens) {
            defs << QStringLiteral("%1,%2,%3,%4,%5,%6").arg(r.x()).arg(r.y()).arg(r.width()).arg(r.height())
                        .arg(screen == QGuiApplication::primaryScreen()).arg(qRound(screen->devicePixelRatio() * 100));
            names << screen->name();
            parts << r.translated(-box.topLeft());
        }
        target.options["monitors"] = defs.join(QLatin1Char(';')).toStdString();
        scroll->setProperty("monitorScreens", names);
        scroll->setProperty("monitorParts", parts);
        options.fitRemote = false; // the tab shows it all, fitted
        options.mode = RemoteView::Options::Mode::Scale;
        options.desktopSize = box.size();
    }
    std::unique_ptr<rdc::SshTunnel> tunnel;
    if (const QString via = QString::fromStdString(c.option("tunnel")); !via.isEmpty()) {
        rdc::SshConnection::Params jump;
        if (const auto server = findSshServer(settings_, via)) {
            jump = rdc::SshTunnel::parse(server->address().toStdString());
            if (server->auth == QLatin1String("publicKey")) jump.keyFile = server->keyFile.toStdString();
            jump.password = c.option("tunnel.password");
        } else { // imported [user@]host[:port]
            jump = rdc::SshTunnel::parse(c.option("tunnel"));
            jump.keyFile = c.option("tunnel.keyFile");
        }
        jump.knownHostsFile = knownHostsFile();
        tunnel = std::make_unique<rdc::SshTunnel>(*view, jump, c.host, c.effectivePort());
        // same local port: stable host:port for RDP's cert store
        const int port = tunnel->listen(40000 + int(qHash(QString::fromStdString(c.id)) % 20000));
        if (!port) {
            QMessageBox::warning(this, tr("SSH tunnel"), tr("Could not open a local port for the tunnel."));
            delete scroll;
            return nullptr;
        }
        target.host = "127.0.0.1";
        target.port = port;
    }

    std::unique_ptr<rdc::DisplaySession> session;
    if (c.protocol == Protocol::Moonlight) {
        session = std::make_unique<rdc::MoonlightSession>(*view, target, (configDir_ + QStringLiteral("/moonlight")).toStdString());
    } else if (c.protocol == Protocol::Android) {
        session = std::make_unique<rdc::ScrcpySession>(*view, target, scrcpyServerPath().toStdString());
    } else if (c.protocol == Protocol::VNC) {
        session = std::make_unique<rdc::VncSession>(*view, target);
    } else if (c.protocol == Protocol::SPICE) {
        session = std::make_unique<rdc::SpiceDisplaySession>(*view, target);
    } else {
        if (target.number("keyboardLayout") == 0) target.options["keyboardLayout"] = std::to_string(detectKeyboardLayout());
        session = std::make_unique<rdc::RdpSession>(*view, target, configDir_.toStdString());
    }
    if (tunnel) session = std::make_unique<rdc::TunneledDisplaySession>(*view, std::move(tunnel), std::move(session));
    view->start(std::move(session), options);
    if (c.protocol == Protocol::Moonlight) {
        if (!gamepads_) gamepads_ = new Gamepads(this);
        view->setGamepads(gamepads_);
    }
    return scroll;
}

void MainWindow::openVmConsole(LibvirtVms* host, const std::string& uuid)
{
#ifdef PORTAL_MUX_LIBVIRT
    const QString name = QStringLiteral("kvm:") + host->uri() + QLatin1Char('/') + QString::fromStdString(uuid);
    if (auto* tab = findChild<KvmGuest*>(name)) {
        showPage(tab);
        return;
    }
    const QPointer<LibvirtVms> alive = host;
    KvmGuest* tab = kvm_->guestTab(host, uuid, [this, alive, uuid](const QString& which) -> QWidget* {
        if (!alive) return nullptr;
        LibvirtVms* host = alive;
        const QString where = host->remote() ? host->name() + QStringLiteral(" · ") : QString();
        const bool serial = which == QLatin1String("serial");
        VmConsole* console = kvm_->console(host, uuid, [this, alive, uuid, where, serial](VmConsole* console) {
            if (!alive) return;
            const LibvirtVms::Vm* vm = alive->vm(uuid);
            if (!vm) return;
            if (serial) {
                Connection c;
                c.protocol = Protocol::Serial;
                c.name = vm->name + " (serial)";
                c.host = vm->name;
                TerminalView* terminal = createTerminal(c, where + tr("serial console"), QStringLiteral("Terminal"));
                connect(terminal, &TerminalView::reconnectRequested, console, &VmConsole::closeDisplay); // its button opens a new one
                console->setProperty("address", where + tr("serial console"));
                console->setDisplay(terminal);
                if (auto session = alive->serialConsole(uuid, *terminal)) terminal->start(std::move(session));
                return;
            }
            if (!vm->display) return;
            const auto& d = *vm->display;
            console->setProperty("protocol", protocolLabel(d.protocol));
            console->setProperty("address", where + QStringLiteral("%1:%2").arg(QString::fromStdString(d.host)).arg(d.port > 0 ? d.port : d.number("tlsPort")));
            console->setDisplay(createDisplay(d));
        }, serial);
        const LibvirtVms::Vm* vm = host->vm(uuid);
        console->setProperty("protocol", serial ? QStringLiteral("Terminal")
                                         : vm && vm->display ? protocolLabel(vm->display->protocol) : QStringLiteral("SPICE"));
        connect(console, &VmConsole::closeRequested, console, &VmConsole::closeDisplay); // an undefined VM's tab closes on its own
        connect(console, &VmConsole::changed, this, &MainWindow::sessionChanged);
        console->follow();
        return console;
    });
    if (!tab) return;
    tab->setObjectName(name);
    tab->setProperty("protocol", QStringLiteral("KVM"));
    addGuestTab(tab, tab->name(), tab->windowTitle());
#else
    (void)host;
    (void)uuid;
#endif
}

void MainWindow::openKvmHost(LibvirtVms* host)
{
#ifdef PORTAL_MUX_LIBVIRT
    const QString name = QStringLiteral("kvmhost:") + host->uri();
    if (auto* tab = findChild<KvmHost*>(name)) {
        showPage(tab);
        return;
    }
    auto* tab = new KvmHost(host);
    tab->setObjectName(name);
    tab->setProperty("protocol", QStringLiteral("KVM"));
    connect(host, &QObject::destroyed, tab, &QObject::deleteLater);
    addSessionTab(tab, tab->name(), host->uri());
#else
    (void)host;
#endif
}

void MainWindow::typeIntoOthers(TerminalView* source, const std::function<void(TerminalView*)>& type)
{
    if (!typeAllAction_->isChecked()) return;
    for (TerminalView* t : findChildren<TerminalView*>()) // tabs, tiles and detached windows
        if (t != source && t->live()) type(t);
}

void MainWindow::fillSnippetsMenu()
{
    snippetsMenu_->clear();
    const TerminalView* terminal = terminalOf(currentPage());
    const QList<snippets::Snippet> list = snippets::load(settings_);
    for (const snippets::Snippet& s : list) {
        QAction* a = snippetsMenu_->addAction(s.label(), this, [this, s] {
            TerminalView* terminal = terminalOf(currentPage());
            if (!terminal || !terminal->live()) return;
            QString command = s.command;
            while (command.endsWith(QLatin1Char('\n')) || command.endsWith(QLatin1Char('\r'))) command.chop(1);
            auto type = [&](TerminalView* t) {
                t->paste(command);
                if (s.run) t->typeKey(Qt::Key_Return, Qt::NoModifier, QStringLiteral("\r"));
            };
            type(terminal);
            typeIntoOthers(terminal, type);
            terminal->setFocus();
        });
        a->setToolTip(s.command);
        a->setEnabled(terminal && terminal->live());
    }
    if (list.isEmpty()) snippetsMenu_->addAction(tr("No snippets yet"))->setEnabled(false);
    snippetsMenu_->addSeparator();
    snippetsMenu_->addAction(icons::lucide("pencil"), tr("&Edit Snippets…"), this, [this] { snippets::edit(this, settings_); });
}

void MainWindow::copyKeyToServer()
{
    QPointer<TerminalView> terminal = terminalOf(currentPage());
    auto* ssh = terminal && terminal->live() ? dynamic_cast<rdc::SshTerminalSession*>(terminal->session()) : nullptr;
    if (!ssh) return;
    const QString title = tr("Copy My Key to Server");
    const QString host = tabs_->tabText(tabs_->indexOf(tabOf(terminal))).remove(QLatin1Char('&'));
    const QString publicPath = sshkeys::pick(this, host);
    if (publicPath.isEmpty() || !terminal) return;
    QFile file(publicPath);
    const QString key = file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readLine()).trimmed() : QString();
    if (!key.contains(QRegularExpression(QStringLiteral("^\\S+ \\S+")))) {
        QMessageBox::warning(this, title, tr("%1 is not a public key.").arg(QDir::toNativeSeparators(publicPath)));
        return;
    }
    ssh->installKey(key.toStdString(), [this, terminal, publicPath, host, title](std::string error, bool added) {
        QMetaObject::invokeMethod(this, [=, this, error = QString::fromStdString(error)] {
            if (!error.isEmpty()) return (void)QMessageBox::warning(this, title, tr("The key was not added: %1").arg(error));
            QString text = added ? tr("%1 lets you in with %2 now.") : tr("%1 already lets you in with %2.");
            text = text.arg(host, QFileInfo(publicPath).fileName());
            // its private half, for a connection that wouldn't try it by itself
            const QString privatePath = publicPath.chopped(4);
            const rdc::Connection* c = terminal ? store_.find(terminal->property("connectionId").toString().toStdString()) : nullptr;
            const std::string keyFile = c ? c->option("keyFile") : std::string();
            if (c && QFileInfo::exists(privatePath) && QDir::cleanPath(QString::fromStdString(keyFile)) != privatePath &&
                (!keyFile.empty() || !sshkeys::triedByDefault(publicPath))) {
                rdc::Connection changed = *c;
                changed.options["keyFile"] = QDir::toNativeSeparators(privatePath).toStdString();
                store_.upsert(changed);
                if (saveStore()) text += QLatin1Char(' ') + tr("This connection logs in with it from now on.");
            } else if (!c && !sshkeys::triedByDefault(publicPath)) {
                text += QLatin1Char(' ') + tr("SSH doesn't try this key by itself: name it with IdentityFile in ~/.ssh/config, or save the connection with it.");
            }
            QMessageBox::information(this, title, text);
        }, Qt::QueuedConnection);
    });
}

void MainWindow::addFilePanel(TerminalView* terminal, const Connection& c, bool shown)
{
    auto* files = new SftpView(c.protocol == Protocol::Local ? rdc::SshConnection::Params{} : rdc::SshConnection::fromConnection(c, knownHostsFile()),
                               settings_, true);
    terminal->setSidePanel(files);
    terminal->setSidePanelShown(shown);
    connect(terminal, &TerminalView::stateChanged, files, [terminal, files](SessionState s) {
        if (s == SessionState::Connected && terminal->sidePanelShown()) files->start(terminal->takeTypedPassword()); // its host key known now
    });
    connect(terminal, &TerminalView::directoryChanged, files, &SftpView::follow);
    connect(terminal, &TerminalView::titleChanged, files, &SftpView::followTitle);
    connect(terminal, &TerminalView::promptShown, files, &SftpView::followTitle);
    connect(files, &SftpView::pathPicked, terminal, [terminal](const QString& path) {
        terminal->paste(shellQuoted(path));
        terminal->setFocus();
    });
    updateSessionActions(); // its Files button
}

void MainWindow::addVmTab(VmConsole* console)
{
    connect(console, &VmConsole::closeRequested, console, &QObject::deleteLater);
    connect(console, &VmConsole::changed, this, [this] {
        updateSessionActions();
        updateActiveList();
        updateStatusInfo();
    });
    addSessionTab(console, console->windowTitle(), tr("Virtual machine"));
    console->follow();
    if (!console->display()) console->setFocus();
    updateSessionActions();
}

ProxmoxSettings* MainWindow::proxmoxTab(const QString& key)
{
    const QString name = QStringLiteral("proxmox:") + key;
    if (auto* tab = findChild<ProxmoxSettings*>(name)) {
        showPage(tab);
        return tab;
    }
    ProxmoxSettings* tab = proxmox_->guestTab(key, [this, key](const QString& serial) -> QWidget* {
        VmConsole* console = proxmox_->console(key, serial);
        if (!console) return nullptr;
        const bool terminal = key.section(QLatin1Char('/'), 2, 2) == QLatin1String("lxc") || !serial.isEmpty();
        console->setProperty("protocol", terminal ? QStringLiteral("Terminal") : QStringLiteral("VNC"));
        connect(console, &VmConsole::closeRequested, console, &VmConsole::closeDisplay); // a removed guest's tab closes on its own
        connect(console, &VmConsole::changed, this, &MainWindow::sessionChanged);
        console->follow();
        return console;
    });
    if (!tab) return nullptr;
    tab->setObjectName(name);
    tab->setProperty("protocol", QStringLiteral("Proxmox"));
    addGuestTab(tab, tab->name(), tab->windowTitle());
    return tab;
}

void MainWindow::openProxmoxConsole(const Connection& c, const QString&, QWidget* replace, const QString& address, QObject* tunnel)
{
    auto* console = qobject_cast<VmConsole*>(replace);
    QScrollArea* scroll = console ? createDisplay(c) : nullptr;
    if (!scroll) {
        delete tunnel;
        return;
    }
    if (tunnel) tunnel->setParent(scroll);
    console->setProperty("protocol", protocolLabel(c.protocol));
    console->setProperty("address", address);
    console->setDisplay(scroll);
}

void MainWindow::openHyperVConsole(const QString& hostId, const std::string& vmId)
{
    const QString key = hostId + QLatin1Char('/') + QString::fromStdString(vmId);
    for (VmConsole* page : findChildren<VmConsole*>()) // also in a detached window: one session per VM
        if (page->property("hypervKey").toString() == key) {
            showPage(page);
            page->setFocus();
            return;
        }
    VmConsole* console = hyperv_->console(hostId, vmId, [this](VmConsole* console, const Connection& c) {
        readSecrets(this, settings_, c, [this, target = QPointer<VmConsole>(console)](Connection c) {
            if (!target) return;
            if (c.password.empty()) c.password = c.option("tunnel.password"); // the server's Windows account
            target->setProperty("address", QString::fromStdString(c.option("address")));
            target->setDisplay(createDisplay(c));
        });
    });
    if (!console) return;
    console->setProperty("hypervKey", key);
    console->setProperty("protocol", QStringLiteral("RDP"));
    addVmTab(console);
}

void MainWindow::openAzureConsole(const QString& key)
{
    const QString name = QStringLiteral("azure:") + key;
    if (auto* tab = findChild<AzureGuest*>(name)) {
        showPage(tab);
        return;
    }
    AzureGuest* tab = azure_->guestTab(key, [this, key](const QString&) -> QWidget* {
        VmConsole* console = azure_->console(key, [this](VmConsole* console, const QString& name, const QString& address, const QUrl& url,
                                                         const QString& token) {
            Connection c;
            c.protocol = Protocol::Serial;
            c.name = name.toStdString();
            c.host = name.toStdString();
            TerminalView* terminal = createTerminal(c, address, {});
            connect(terminal, &TerminalView::reconnectRequested, console, &VmConsole::closeDisplay); // its button opens a new one
            console->setProperty("address", address);
            console->setDisplay(terminal);
            terminal->start(std::make_unique<AzureSerial>(*terminal, url, token));
        });
        if (!console) return nullptr;
        console->setProperty("protocol", protocolLabel(Protocol::Serial));
        connect(console, &VmConsole::closeRequested, console, &VmConsole::closeDisplay); // a deleted VM's tab closes on its own
        connect(console, &VmConsole::changed, this, &MainWindow::sessionChanged);
        console->follow();
        return console;
    });
    if (!tab) return;
    tab->setObjectName(name);
    tab->setProperty("protocol", QStringLiteral("Azure"));
    addGuestTab(tab, tab->name(), tab->name());
}

void MainWindow::openProxmoxTerminal(const QString& key, QWidget* replace, const QString& name, const QString& address,
                                     const std::function<std::unique_ptr<rdc::TerminalSession>(rdc::TerminalListener&)>& make)
{
    auto* console = qobject_cast<VmConsole*>(replace);
    if (auto* old = qobject_cast<TerminalView*>(replace)) return old->start(make(*old)); // a node's shell, again
    if (!console && !replace) { // a node's shell: its own tab
        Connection c;
        c.protocol = Protocol::Serial;
        c.name = name.toStdString();
        c.host = address.toStdString();
        TerminalView* terminal = createTerminal(c, address, QStringLiteral("Terminal"));
        addSessionTab(terminal, name, address);
        connect(terminal, &TerminalView::reconnectRequested, this, [this, terminal, key] { proxmox_->nodeShell(key, terminal); });
        terminal->start(make(*terminal));
        terminal->setFocus();
        updateSessionActions();
        return;
    }
    if (!console) return;
    Connection c;
    c.protocol = Protocol::Serial;
    c.name = name.toStdString();
    c.host = address.toStdString();
    TerminalView* terminal = createTerminal(c, address, QStringLiteral("Terminal"));
    console->setProperty("address", address);
    console->setDisplay(terminal);
    terminal->start(make(*terminal));
}

std::string MainWindow::knownHostsFile() const { return (configDir_ + QStringLiteral("/known_hosts")).toStdString(); }

void MainWindow::openTestPattern()
{
    auto* view = new RemoteView;
    auto* scroll = new QScrollArea;
    scroll->setBackgroundRole(QPalette::Shadow);
    scroll->setWidget(view);
    scroll->setProperty("protocol", QStringLiteral("Test"));
    addSessionTab(scroll, tr("Test pattern"), {});
    view->setWindowShortcuts(fullScreenAction_->shortcuts() + paletteAction_->shortcuts());
    view->start(std::make_unique<rdc::TestPatternSession>(*view), RemoteView::Options{});
    view->setFocus();
    updateSessionActions();
}

void MainWindow::sessionChanged()
{
    updateSessionActions();
    updateStatusInfo();
}

void MainWindow::addGuestTab(GuestTab* tab, const QString& name, const QString& toolTip) // a VM's tab: its console takes the keys when shown
{
    connect(tab, &GuestTab::pageChanged, this, [this, tab] {
        sessionChanged();
        if (!tab->consoleShown()) return;
        if (RemoteView* view = viewOf(tab)) view->setFocus();
        else if (TerminalView* terminal = terminalOf(tab)) terminal->setFocus();
    });
    tab->setPagesShown(pagesAction_->isChecked());
    addSessionTab(tab, name, toolTip);
}

void MainWindow::showPage(QWidget* page) // its tab, or its detached window
{
    if (auto* window = dynamic_cast<DetachedWindow*>(page->window())) {
        window->raise();
        window->activateWindow();
    } else {
        tabs_->setCurrentIndex(tabs_->indexOf(page));
    }
}

void MainWindow::addSessionTab(QWidget* page, const QString& name, const QString& toolTip, int at)
{
    if (sidebarMode_ == SidebarMode::Overlay) setSidebar(SidebarMode::Collapsed, -1);
    const int index = at < 0 ? tabs_->addTab(page, name) : tabs_->insertTab(at, page, name);
    tabs_->setTabToolTip(index, toolTip);
    connect(page, &QObject::destroyed, this, &MainWindow::updateActiveList, Qt::QueuedConnection); // once the tab is gone
    tabs_->setCurrentIndex(index);
    updateActiveList();
}

void MainWindow::updateActiveList()
{
    if (keepActiveList_) { // only the current tab changed, by a press in it
        if (QTreeWidgetItem* item = active_->currentItem()) item->setIcon(0, tabs_->tabIcon(tabs_->currentIndex()));
        return fillSessionsMenu();
    }
    const QSignalBlocker block(active_);
    const Rebuild quiet(active_);
    active_->clear();
    std::map<QString, QTreeWidgetItem*> groups; // alphabetical
    auto groupOf = [&](QWidget* page) {
        const QString protocol = page->property("protocol").toString();
        QTreeWidgetItem*& group = groups[protocol.toLower()];
        if (!group) {
            group = new QTreeWidgetItem({protocol});
            group->setIcon(0, protocolIcon(protocol));
            group->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable | Qt::ItemIsDropEnabled); // drops: between its sessions
            group->setData(0, FoldRole, protocol);
        }
        return group;
    };
    for (int i = 0; i < tabs_->count(); ++i) {
        auto* item = new QTreeWidgetItem(groupOf(tabs_->widget(i)), {tabs_->tabText(i)});
        item->setIcon(0, tabs_->tabIcon(i));
        item->setToolTip(0, tabs_->tabToolTip(i));
        item->setData(0, IdRole, i);
        item->setFlags(item->flags() & ~Qt::ItemIsDropEnabled);
        if (i == tabs_->currentIndex()) active_->setCurrentItem(item);
    }
    for (QWidget* top : QApplication::topLevelWidgets()) {
        auto* window = dynamic_cast<DetachedWindow*>(top);
        if (!window || !window->page()) continue; // being reattached or closed
        auto* item = new QTreeWidgetItem(groupOf(window->page()), {tr("%1 (detached)").arg(window->title)});
        item->setToolTip(0, window->toolTip);
        item->setData(0, WindowRole, QVariant::fromValue<QObject*>(window));
        item->setFlags(item->flags() & ~(Qt::ItemIsDropEnabled | Qt::ItemIsDragEnabled));
    }
    for (auto& [name, group] : groups) {
        group->setText(0, QStringLiteral("%1 (%2)").arg(group->text(0)).arg(group->childCount()));
        active_->addTopLevelItem(group);
        sessionsFolding_->apply(group);
    }
    for (int i = 0; i < active_->topLevelItemCount(); ++i)
        for (int j = 0; j < active_->topLevelItem(i)->childCount(); ++j)
            if (const QVariant id = active_->topLevelItem(i)->child(j)->data(0, IdRole); id.isValid() && id.toInt() == tabs_->currentIndex())
                active_->setCurrentItem(active_->topLevelItem(i)->child(j)); // after adding: items outside the tree can't be current
    updateSessionMoves();
    fillSessionsMenu(); // also for macOS's menu search, which doesn't open it
}

const QTreeWidgetItem* MainWindow::sessionNeighbour(bool up) const
{
    QTreeWidgetItem* item = active_->currentItem();
    const QTreeWidgetItem* group = item ? item->parent() : nullptr;
    if (!group || !item->data(0, IdRole).isValid()) return nullptr;
    const QTreeWidgetItem* next = group->child(group->indexOfChild(item) + (up ? -1 : 1));
    return next && next->data(0, IdRole).isValid() ? next : nullptr;
}

void MainWindow::updateSessionMoves()
{
    sessionUp_->setEnabled(sessionNeighbour(true));
    sessionDown_->setEnabled(sessionNeighbour(false));
    const QTreeWidgetItem* item = active_->currentItem();
    sessionSort_->setEnabled(item && !item->parent() && item->childCount() > 1);
}

void MainWindow::sortSessions()
{
    const QTreeWidgetItem* group = active_->currentItem();
    if (!group || group->parent()) return;
    const QVariant id = group->data(0, FoldRole);
    std::vector<int> places;
    std::vector<QWidget*> pages;
    for (int j = 0; j < group->childCount(); ++j)
        if (const QVariant i = group->child(j)->data(0, IdRole); i.isValid()) {
            places.push_back(i.toInt());
            pages.push_back(tabs_->widget(i.toInt()));
        }
    QCollator collator;
    collator.setCaseSensitivity(Qt::CaseInsensitive);
    collator.setNumericMode(true); // "Server 2" before "Server 10"
    std::stable_sort(pages.begin(), pages.end(),
                     [&](QWidget* a, QWidget* b) { return collator(tabs_->tabText(tabs_->indexOf(a)), tabs_->tabText(tabs_->indexOf(b))); });
    for (size_t k = 0; k < pages.size(); ++k)
        swapTabs(tabs_->tabBar(), places[k], tabs_->indexOf(pages[k]));
    for (int g = 0; g < active_->topLevelItemCount(); ++g) // rebuilt: the group selected again
        if (active_->topLevelItem(g)->data(0, FoldRole) == id) active_->setCurrentItem(active_->topLevelItem(g));
}

void MainWindow::updateStatusInfo()
{
    QWidget* page = tabPage(); // the main window's tab, also while a detached window is active
    QString size, scale, fps, mode;
    if (RemoteView* view = viewOf(page)) {
        const RemoteView::DisplayInfo d = view->displayInfo();
        if (d.size.isValid()) {
            size = QStringLiteral("%1×%2").arg(d.size.width()).arg(d.size.height());
            scale = d.percent == 100 ? tr("1:1") : tr("%1%").arg(d.percent);
            fps = tr("%1 fps").arg(d.fps);
        }
        mode = d.viewOnly ? tr("View only") : d.grabbed ? tr("Keys grabbed") : QString();
    } else if (auto* terminal = terminalOf(page)) {
        size = QStringLiteral("%1×%2").arg(terminal->grid().width()).arg(terminal->grid().height());
    }
    if (auto* console = qobject_cast<VmConsole*>(sessionOf(page))) mode = console->state();
    const auto set = [](QLabel* cell, const QString& text) {
        cell->setText(text);
        cell->setVisible(!text.isEmpty());
    };
    set(protocolCell_, protocolOf(page));
    set(addressCell_, sessionOf(page) ? sessionOf(page)->property("address").toString() : QString());
    set(sizeCell_, size);
    set(scaleCell_, scale);
    set(fpsCell_, fps);
    set(modeCell_, mode);
}

void MainWindow::showSessionState(QWidget* page, const QString& name, SessionState state)
{
    page->setProperty("sessionState", int(state));
    if (state == SessionState::Connected && !page->property("wasConnected").toBool()) { // not on reconnects in the same tab
        page->setProperty("wasConnected", true);
        if (QWidget* sessions = views_->findChild<QWidget*>(QStringLiteral("active"), Qt::FindDirectChildrenOnly);
            sessions && sidebarMode_ == SidebarMode::Docked)
            setSidebar(SidebarMode::Docked, views_->indexOf(sessions));
    }
    QWidget* current = tabs_->currentWidget();
    if (!current || (current != page && !current->isAncestorOf(page))) return; // another tab's
    static const char* text[] = {QT_TR_NOOP("Disconnected"), QT_TR_NOOP("Connecting…"), QT_TR_NOOP("Connected"), QT_TR_NOOP("Error")};
    status_->showMessage(QStringLiteral("%1: %2").arg(name, tr(text[int(state)])), state == SessionState::Connected ? 3000 : 0);
}

void MainWindow::styleStatusCells()
{
    status_->setStyleSheet(QStringLiteral("QStatusBar QLabel { border: 1px solid %1; border-radius: 2px; padding: 0 6px; }"
                                          "QStatusBar QLabel#typeAll { background: palette(highlight); color: palette(highlighted-text); }")
                               .arg(lineColor().name()));
}

void MainWindow::showUsbDevices()
{
    QPointer<RemoteView> view = currentView();
    if (!view || !view->session()) return;
    if (!view->session()->canRedirectUsb()) {
        QMessageBox::information(this, tr("USB Devices"),
                                 tr("This VM can't take USB devices: it needs USB redirectors (virt-manager: Add Hardware → USB "
                                    "Redirection, type SPICE channel), and the session must be connected."));
        return;
    }
    QDialog dialog(this);
    dialog.setWindowTitle(tr("USB Devices"));
    auto* hint = new QLabel(tr("A ticked device belongs to the VM: this computer can't use it until you untick it or disconnect."));
    hint->setWordWrap(true);
    auto* list = new QListWidget;
    std::function<void()> fill = [&] {
        if (!view) return dialog.reject(); // the session closed
        const QSignalBlocker block(list);
        list->clear();
        for (const auto& d : view->session()->usbDevices()) {
            auto* item = new QListWidgetItem(QString::fromStdString(d.name), list);
            item->setData(Qt::UserRole, QString::fromStdString(d.id));
            item->setCheckState(d.redirected ? Qt::Checked : Qt::Unchecked);
        }
        if (!list->count()) new QListWidgetItem(tr("No USB devices found"), list);
    };
    connect(list, &QListWidget::itemChanged, &dialog, [&](QListWidgetItem* item) {
        if (!view || !item->data(Qt::UserRole).isValid()) return;
        item->setFlags(item->flags() & ~Qt::ItemIsEnabled); // until spice-glib answers
        view->session()->redirectUsb(item->data(Qt::UserRole).toString().toStdString(), item->checkState() == Qt::Checked,
                                     [&, alive = QPointer<QDialog>(&dialog)](std::string error) {
                                         if (!alive) return; // closed meanwhile: dialog and fill are gone
                                         if (!error.empty()) QMessageBox::warning(&dialog, tr("USB Devices"), QString::fromStdString(error));
                                         QTimer::singleShot(0, &dialog, fill); // not inside the item's own signal
                                     });
    });
    fill();
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    auto* layout = new QVBoxLayout(&dialog);
    layout->addWidget(hint);
    layout->addWidget(list);
    layout->addWidget(buttons);
    dialog.resize(560, 360);
    dialog.exec();
}

void MainWindow::toggleMonitors(QWidget* page)
{
    const auto open = page->findChildren<QWidget*>(QStringLiteral("monitorWindow"), Qt::FindDirectChildrenOnly);
    for (QWidget* w : open) w->deleteLater();
    if (!open.isEmpty()) return;
    auto* view = page->findChild<RemoteView*>();
    const QStringList names = page->property("monitorScreens").toStringList();
    const QVariantList parts = page->property("monitorParts").toList();
    QPointer<QWidget> alive(page);
    QWidget* first = nullptr;
    for (int i = 0; view && i < names.size() && i < parts.size(); ++i) {
        const auto screens = QGuiApplication::screens();
        const auto screen = std::find_if(screens.begin(), screens.end(), [&](QScreen* s) { return s->name() == names[i]; });
        if (screen == screens.end()) continue; // unplugged since connecting
        auto* window = new MonitorWindow(view, parts[i].toRect(), *screen, fullScreenAction_->shortcut(),
                                         [this, alive] { if (alive) toggleMonitors(alive); }, page);
        window->setObjectName(QStringLiteral("monitorWindow"));
        window->showFullScreen();
        if (!first) first = window;
    }
    if (first) {
        first->activateWindow();
        first->setFocus();
        status_->showMessage(tr("%1 leaves full screen").arg(fullScreenAction_->shortcut().toString(QKeySequence::NativeText)), 5000);
    }
}

void MainWindow::updateNumLockCell()
{
    const auto locks = localLockKeys();
    numCell_->setVisible(locks.has_value());
    numCell_->setEnabled(locks && (*locks & rdc::NumLock)); // dimmed while off
}

void MainWindow::updateWindowTitle()
{
    const QString title = tabs_->tabText(tabs_->currentIndex()).remove(QLatin1Char('&')); // the session's name, not its terminal's title
    setWindowTitle(title.isEmpty() ? QStringLiteral("Portal Mux") : tr("%1 — Portal Mux").arg(title));
}

void MainWindow::closeTab(int index) // after asking, if it is live
{
    const QPointer<QWidget> page = tabs_->widget(index); // another tab may close while the question is open
    if (page && confirmCloseTab(index) && page) delete page;
}

bool MainWindow::confirmCloseTab(int index)
{
    QWidget* page = tabs_->widget(index);
    const auto* view = page ? page->findChild<RemoteView*>() : nullptr;
    const auto* terminal = terminalOf(page);
    bool live = (view && view->live()) || (terminal && terminal->live());
    for (const TerminalView* t : page ? page->findChildren<TerminalView*>() : QList<TerminalView*>()) live = live || t->live(); // a split's
    if (!live) return true;
    return prompts::confirm(this, tr("Close Tab"), tr("Disconnect from \"%1\" and close its tab?").arg(tabs_->tabText(index).remove(QLatin1Char('&'))),
                            tr("&Disconnect"));
}

QWidget* MainWindow::currentPage() const
{
    if (DetachedWindow* window = activeDetached()) return window->page();
    return tabPage();
}

QWidget* MainWindow::tabPage() const
{
    QWidget* page = tabs_->currentWidget();
    auto* split = qobject_cast<SplitView*>(page);
    return split ? split->current() : page;
}

QWidget* MainWindow::tabOf(QWidget* widget) const
{
    for (QWidget* w = widget; w; w = w->parentWidget())
        if (tabs_->indexOf(w) >= 0) return w;
    return nullptr;
}

RemoteView* MainWindow::currentView() const
{
    return viewOf(currentPage());
}

void MainWindow::detachTab(int index)
{
    QWidget* page = tabs_->widget(index);
    if (!page) return;
    auto* window = new DetachedWindow(this, [this](DetachedWindow* w) { reattach(w); });
    window->title = tabs_->tabText(index);
    window->toolTip = tabs_->tabToolTip(index);
    window->setWindowTitle(tr("%1 — Portal Mux").arg(QString(window->title).remove(QLatin1Char('&'))));
    const QSize size = page->size();
    tabs_->removeTab(index);
    window->setCentralWidget(page);
    page->show(); // the tab widget hid it
    connect(page, &QObject::destroyed, window, &QObject::deleteLater); // the session ended
    auto* bar = window->addToolBar(tr("Session"));
    bar->setMovable(false);
    bar->setToolButtonStyle(Qt::ToolButtonIconOnly);
    capsules(bar, {8, 6, 8, 6}, toolBarStyle_);
    applyToolBarStyle();
    auto* attach = bar->addAction(icons::lucide("undo-2"), tr("&Attach to the Main Window"));
    attach->setToolTip(tr("Back into a tab (closing this window does the same)"));
    window->bar = bar;
    window->attach = attach;
    connect(attach, &QAction::triggered, window, [this, window] { reattach(window); });
    fillSessionBar(bar, QList<QAction*>{attach, nullptr} + sessionTools(page));
    window->resize(size + QSize(0, bar->sizeHint().height()));
    window->move(geometry().topLeft() + QPoint(48, 48));
    window->show();
    page->setFocus();
    updateActiveList();
    updateSessionActions();
    updateStatusInfo();
}

void MainWindow::reattach(QWidget* detached)
{
    auto* window = static_cast<DetachedWindow*>(detached);
    QWidget* page = window->takeCentralWidget();
    if (!page) return;
    disconnect(page, &QObject::destroyed, window, nullptr);
    if (window->isFullScreen()) window->setWindowState(window->windowState() & ~Qt::WindowFullScreen);
    window->deleteLater();
    const int index = tabs_->addTab(page, window->title);
    tabs_->setTabToolTip(index, window->toolTip);
    tabs_->setCurrentIndex(index);
    page->show();
    activateWindow();
    page->setFocus();
    updateActiveList();
}

QList<QAction*> MainWindow::sessionTools(QWidget* page) const
{
    if (!page) return {};
    const QString protocol = protocolOf(page);
    auto* guest = qobject_cast<GuestTab*>(page);
    auto is = [&](std::initializer_list<const char*> names) {
        return std::any_of(names.begin(), names.end(), [&](const char* name) { return protocol == QLatin1String(name); });
    };
    QList<QAction*> tools; // nullptr: a separator
    if (qobject_cast<VmConsole*>(page) || guest) tools << page->actions() << nullptr; // its power buttons
    if (guest && !guest->consoleShown()) return tools << disconnectAction_; // closes its tab, the console too
    tools << fullScreenAction_;
    if (guest || viewOf(page)) tools << viewMenu_->menuAction();
    if (viewOf(page)) {
        tools << screenshotAction_ << nullptr;
        if (!is({"Moonlight", "Test"})) tools << clipboardAction_;
        if (!is({"Android", "Test"})) tools << keyboardMenu_->menuAction();
        if (is({"SPICE"})) tools << usbAction_;
        if (is({"Moonlight"})) tools << relaunchAction_;
    } else if (TerminalView* terminal = terminalOf(page)) {
        if (terminal->sidePanel()) tools << filesAction_;
        tools << snippetsMenu_->menuAction() << nullptr << typeAllAction_;
        if (splitOf(terminal)) tools << splitMenu_->menuAction();
        tools << nullptr << reconnectAction_;
    }
    return tools << nullptr << disconnectAction_;
}

void MainWindow::fillSessionBar(QToolBar* bar, const QList<QAction*>& tools)
{
    QList<QAction*> actions;
    int separator = 0;
    for (int i = 0; i < tools.size(); ++i) {
        QAction* a = tools.at(i);
        if (!a && (actions.isEmpty() || !tools.value(i - 1) || i + 1 == tools.size())) continue; // no doubled or leading separator
        if (!a && tools.value(i + 1) == disconnectAction_ && i + 2 == tools.size()) { // Close at the right end
            auto* spacer = bar->findChild<QWidgetAction*>(QStringLiteral("spacer"), Qt::FindDirectChildrenOnly);
            if (!spacer) {
                spacer = new QWidgetAction(bar);
                spacer->setObjectName(QStringLiteral("spacer"));
                auto* stretch = new QWidget;
                stretch->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
                spacer->setDefaultWidget(stretch);
            }
            actions << spacer;
            continue;
        }
        if (!a && separator == separators_.size()) { // as many as a toolbar needs: a VM's SPICE console has five
            separators_ << new QAction(this);
            separators_.last()->setSeparator(true);
        }
        actions << (a ? a : separators_.at(separator++));
    }
    if (bar->actions() == actions) return;
    bar->clear();
    bar->addActions(actions);
    for (QAction* a : actions)
        if (auto* button = qobject_cast<QToolButton*>(bar->widgetForAction(a)); button && a->menu())
            button->setPopupMode(QToolButton::InstantPopup); // the menu opens on click
    if (bar == sessionBar_ && !bar->property("capsules").toBool()) { // as wide as it can, with text
        bar->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        sessionBarTextWidth_ = bar->sizeHint().width();
        if (bar->width() < sessionBarTextWidth_) bar->setToolButtonStyle(Qt::ToolButtonIconOnly);
    }
}

void MainWindow::updateSessionActions()
{
    QWidget* page = tabPage();
    QList<QAction*> barTools = sessionTools(page);
    const bool closable = !barTools.isEmpty() && barTools.last() == disconnectAction_;
    if (closable) barTools.removeLast(); // in closeBar_
    fillSessionBar(sessionBar_, barTools);
    closeBar_->setVisible(closable);
    fillSessionBar(fullScreenBar_, sessionTools(page));
    for (QWidget* top : QApplication::topLevelWidgets()) // a detached page's tools change too: a guest tab's console shown
        if (auto* d = dynamic_cast<DetachedWindow*>(top); d && d->bar && d->page()) fillSessionBar(d->bar, QList<QAction*>{d->attach, nullptr} + sessionTools(d->page()));
    QList<QAction*> tools = sessionTools(page); // the toolbar's, then what has no button, Disconnect last
    if (page) {
        if (!tools.isEmpty() && tools.last() == disconnectAction_) tools.resize(tools.size() - 2);
        if (protocolOf(page) == QLatin1String("SSH") && terminalOf(page)) tools << nullptr << copyKeyAction_;
        tools << nullptr << detachAction_ << nullptr << disconnectAction_;
    }
    toolsMenu_->clear();
    for (QAction* a : tools) {
        if (a) toolsMenu_->addAction(a);
        else toolsMenu_->addSeparator();
    }
    if (toolsMenu_->isEmpty()) toolsMenu_->addAction(tr("No session"))->setEnabled(false);
    sessionRow_->setVisible((closable || !sessionBar_->actions().isEmpty()) && !isFullScreen() && toolBarAction_->isChecked());
    RemoteView* view = currentView();
    viewMenu_->clear();
    if (view) viewMenu_->addAction(scaleAction_);
    if (qobject_cast<GuestTab*>(currentPage())) viewMenu_->addAction(pagesAction_);
    if (view) viewMenu_->addActions({viewOnlyAction_, localCursorAction_});
    keyboardMenu_->clear();
    keyboardMenu_->addAction(grabKeysAction_);
    if (protocolOf(currentPage()) != QLatin1String("Moonlight")) keyboardMenu_->addMenu(sendKeysMenu_);
    for (QAction* a : {screenshotAction_, viewOnlyAction_, clipboardAction_, localCursorAction_, grabKeysAction_, scaleAction_,
                       sendKeysMenu_->menuAction()})
        a->setEnabled(view);
    reconnectAction_->setEnabled(view || terminalOf(currentPage()));
    const TerminalView* terminal = terminalOf(currentPage());
    filesAction_->setEnabled(terminal && terminal->sidePanel());
    copyKeyAction_->setEnabled(terminal && terminal->live() && dynamic_cast<rdc::SshTerminalSession*>(terminal->session()));
    filesAction_->setChecked(terminal && terminal->sidePanelShown());
    usbAction_->setEnabled(view && protocolOf(currentPage()) == QLatin1String("SPICE"));
    relaunchAction_->setEnabled(view && protocolOf(currentPage()) == QLatin1String("Moonlight"));
    detachAction_->setEnabled(tabs_->count() > 0);
    splitMenu_->menuAction()->setEnabled(terminal && splitOf(terminal));
    fullScreenAction_->setEnabled(currentPage() || isFullScreen());
    disconnectAction_->setEnabled(currentPage());
    const RemoteView::Options o = view ? view->options() : RemoteView::Options{};
    viewOnlyAction_->setChecked(view && o.viewOnly);
    clipboardAction_->setChecked(view && o.clipboard);
    localCursorAction_->setChecked(view && o.localCursor);
    grabKeysAction_->setChecked(view && o.grabKeys);
    scaleAction_->setChecked(view && o.mode == RemoteView::Options::Mode::Scale);
}

void MainWindow::changeEvent(QEvent* event)
{
    QMainWindow::changeEvent(event);
    if (event->type() == QEvent::PaletteChange) {
        styleStatusCells();
        if (isVisible()) applySidebar(); // the tint was taken from the old palette
    }
    if (event->type() == QEvent::WindowStateChange && isFullScreen() != fullScreenPoll_.isActive())
        applyFullScreen(isFullScreen()); // also when the window manager switched it
}

void MainWindow::closeEvent(QCloseEvent* event)
{
    QStringList open; // saved connections only: a quick connection or a VM console has no id
    auto note = [&open](QWidget* page) {
        if (const QString id = page ? page->property("connectionId").toString() : QString(); !id.isEmpty()) open << id;
    };
    for (int i = 0; i < tabs_->count(); ++i) note(tabs_->widget(i));
    for (QMainWindow* window : findChildren<QMainWindow*>(Qt::FindDirectChildrenOnly))
        if (auto* detached = dynamic_cast<DetachedWindow*>(window)) note(detached->page());
    settings_->setValue(QStringLiteral("session/openTabs"), open);
    for (QMainWindow* window : findChildren<QMainWindow*>(Qt::FindDirectChildrenOnly))
        if (dynamic_cast<DetachedWindow*>(window)) delete window; // their sessions end with the app
    settings_->setValue(QStringLiteral("window/geometry"), saveGeometry());
    if (sidebarMode_ == SidebarMode::Docked && views_->isVisible()) panelWidth_ = views_->width();
    settings_->setValue(QStringLiteral("window/sidebarWidth"), panelWidth_);
    settings_->setValue(QStringLiteral("window/sidebarView"), views_->currentWidget()->objectName());
    settings_->setValue(QStringLiteral("window/sidebarCollapsed"), sidebarMode_ != SidebarMode::Docked);
    QMainWindow::closeEvent(event);
}

void MainWindow::reopenTabs()
{
    if (!settings_->value(QStringLiteral("session/reopenTabs"), true).toBool()) return;
    const QStringList ids = settings_->value(QStringLiteral("session/openTabs")).toStringList();
    QTimer::singleShot(0, this, [this, ids] { // once the window is up
        for (const QString& id : ids) connectTo(id.toStdString());
    });
}

std::vector<int> MainWindow::viewOrder() const
{
    std::vector<int> order;
    for (const QString& key : settings_->value(QStringLiteral("sidebar/viewOrder")).toStringList())
        for (int i = 0; i < int(sidebarViews_.size()); ++i)
            if (sidebarViews_[size_t(i)].key == key && std::find(order.begin(), order.end(), i) == order.end()) order.push_back(i);
    for (int i = 0; i < int(sidebarViews_.size()); ++i) // new ones, and all when none was moved
        if (std::find(order.begin(), order.end(), i) == order.end()) order.push_back(i);
    return order;
}

void MainWindow::applyViewOrder()
{
    const std::vector<int> order = viewOrder();
    activityBar_->setOrder(order);
    for (const SidebarView& v : sidebarViews_) activityBar_->removeAction(v.shown);
    for (int i : order) activityBar_->addAction(sidebarViews_[size_t(i)].shown);
    for (QAction* a : {sidebarSeparator_, sidebarSettings_}) {
        activityBar_->removeAction(a);
        activityBar_->addAction(a);
    }
}

// a split tab's panes: 1 for a pane, {"o": "h" or "v", "c": [...], "s": [sizes]} for a splitter
static QJsonValue layoutOf(QWidget* w)
{
    auto* splitter = qobject_cast<QSplitter*>(w);
    if (!splitter) return 1;
    QJsonArray children, sizes;
    for (int i = 0; i < splitter->count(); ++i) children << layoutOf(splitter->widget(i));
    for (int size : splitter->sizes()) sizes << size;
    return QJsonObject{{"o", splitter->orientation() == Qt::Horizontal ? "h" : "v"}, {"c", children}, {"s", sizes}};
}

void MainWindow::splitLike(QWidget* pane, const QJsonValue& layout)
{
    const QJsonArray children = layout["c"].toArray();
    if (children.size() < 2) return;
    const Qt::Orientation o = layout["o"].toString() == QLatin1String("v") ? Qt::Vertical : Qt::Horizontal;
    std::vector<QPointer<QWidget>> panes{pane};
    for (qsizetype i = 1; i < children.size(); ++i) { // the siblings first: a nested split would take the place
        auto* terminal = qobject_cast<TerminalView*>(panes.back().data());
        if (!terminal) return;
        emit terminal->splitRequested(o);
        auto* splitter = qobject_cast<QSplitter*>(terminal->parentWidget());
        if (!splitter || splitter->indexOf(terminal) + 1 >= splitter->count()) return;
        panes.push_back(splitter->widget(splitter->indexOf(terminal) + 1));
    }
    QPointer<QSplitter> splitter = qobject_cast<QSplitter*>(panes[1]->parentWidget());
    for (qsizetype i = 0; i < children.size(); ++i)
        if (panes[size_t(i)]) splitLike(panes[size_t(i)], children[i]);
    QList<int> sizes;
    for (const QJsonValue& s : layout["s"].toArray()) sizes << s.toInt();
    if (splitter && sizes.size() == splitter->count()) splitter->setSizes(sizes);
}

static QJsonArray workspaces(QSettings* settings)
{
    return QJsonDocument::fromJson(settings->value(QStringLiteral("workspaces/list")).toByteArray()).array();
}

void MainWindow::saveWorkspace()
{
    QJsonArray tabs; // saved connections only, as the tabs reopened at start
    auto note = [&tabs](QWidget* page) {
        const QString id = page ? page->property("connectionId").toString() : QString();
        if (id.isEmpty()) return;
        QJsonObject tab{{"id", id}};
        if (auto* split = qobject_cast<SplitView*>(page); split && split->count() > 1)
            tab["layout"] = layoutOf(split->findChild<QSplitter*>(Qt::FindDirectChildrenOnly));
        tabs << tab;
    };
    for (int i = 0; i < tabs_->count(); ++i) note(tabs_->widget(i));
    for (QMainWindow* window : findChildren<QMainWindow*>(Qt::FindDirectChildrenOnly))
        if (auto* detached = dynamic_cast<DetachedWindow*>(window)) note(detached->page());
    if (tabs.isEmpty()) {
        QMessageBox::information(this, tr("Save Workspace"), tr("No saved connection is open. A workspace keeps the tabs of saved connections."));
        return;
    }
    bool ok = false;
    const QString name = QInputDialog::getText(this, tr("Save Workspace"), tr("Name of the workspace (%n tab(s)):", nullptr, int(tabs.size())),
                                               QLineEdit::Normal, {}, &ok).trimmed();
    if (!ok || name.isEmpty()) return;
    QJsonArray list = workspaces(settings_);
    for (qsizetype i = 0; i < list.size(); ++i)
        if (list.at(i)["name"].toString() == name) {
            if (QMessageBox::question(this, tr("Save Workspace"), tr("Replace the workspace \"%1\"?").arg(name)) != QMessageBox::Yes) return;
            list.removeAt(i);
            break;
        }
    list << QJsonObject{{"name", name}, {"tabs", tabs}};
    settings_->setValue(QStringLiteral("workspaces/list"), QJsonDocument(list).toJson(QJsonDocument::Compact));
    status_->showMessage(tr("Workspace \"%1\" saved").arg(name), 4000);
}

void MainWindow::openWorkspace(const QString& name)
{
    for (const QJsonValue& w : workspaces(settings_)) {
        if (w["name"].toString() != name) continue;
        for (const QJsonValue& tab : w["tabs"].toArray()) {
            const std::string id = tab["id"].toString().toStdString();
            if (!findConnection(id)) continue; // deleted since
            if (tab["layout"].isObject()) pendingLayouts_.emplace(id, tab["layout"]);
            connectTo(id);
        }
    }
}

void MainWindow::showPalette()
{
    std::vector<palette::Entry> entries;
    fillSessionsMenu();
    for (QAction* a : sessionsMenu_->actions())
        if (a->isCheckable() && a->isEnabled()) entries.push_back({a->icon(), a->text(), tr("Tab"), [a = QPointer<QAction>(a)] { if (a) a->trigger(); }});
    const QStringList order = settings_->value(QStringLiteral("connections/recent")).toStringList(); // recent ones first
    std::vector<const Connection*> connections;
    for (const Connection& c : store_.all()) connections.push_back(&c);
    const auto rank = [&](const Connection* c) {
        const qsizetype i = order.indexOf(QString::fromStdString(c->id));
        return i < 0 ? order.size() : i;
    };
    std::stable_sort(connections.begin(), connections.end(), [&](const Connection* a, const Connection* b) { return rank(a) < rank(b); });
    for (const Connection* c : connections) {
        QString detail = tr("Connect");
        if (!c->group.empty()) detail += QStringLiteral(" · ") + QString::fromStdString(c->group);
        if (!c->host.empty()) detail += QStringLiteral(" · ") + QString::fromStdString(c->host);
        entries.push_back({protocolIcon(protocolLabel(c->protocol)), QString::fromStdString(c->name), detail,
                           [this, id = c->id] { connectTo(id); }});
    }
    std::function<void(QMenu*, const QString&)> walk = [&](QMenu* menu, const QString& path) {
        for (QAction* a : menu->actions()) {
            if (a->isSeparator() || !a->isVisible() || a == paletteAction_) continue;
            const QString text = QString(a->text()).remove(QLatin1Char('&'));
            if (a->menu()) {
                walk(a->menu(), path + QStringLiteral(" › ") + text);
                continue;
            }
            if (!a->isEnabled() || text.isEmpty()) continue;
            entries.push_back({a->icon(), a->isCheckable() ? text + (a->isChecked() ? tr(" (on)") : tr(" (off)")) : text, path,
                               [a = QPointer<QAction>(a)] { if (a) a->trigger(); }});
        }
    };
    for (QAction* top : menuBar()->actions())
        if (QMenu* menu = top->menu(); menu && menu != sessionsMenu_) walk(menu, QString(top->text()).remove(QLatin1Char('&')));
    for (QAction* a : sessionsMenu_->actions())
        if (a->menu()) walk(a->menu(), QString(sessionsMenu_->title()).remove(QLatin1Char('&')) + QStringLiteral(" › ") + QString(a->text()).remove(QLatin1Char('&')));
    palette::show(QApplication::activeWindow() ? QApplication::activeWindow() : this, std::move(entries));
}

void MainWindow::fillSessionsMenu()
{
    sessionsMenu_->clear();
    auto add = [this](QWidget* page, const QString& text, bool current, std::function<void()> show) {
        QAction* a = sessionsMenu_->addAction(protocolIcon(page->property("protocol").toString()), text);
        a->setCheckable(true);
        a->setChecked(current);
        connect(a, &QAction::triggered, this, show);
    };
    for (int g = 0; g < active_->topLevelItemCount(); ++g) // in the Tabs panel's order
        for (int j = 0; j < active_->topLevelItem(g)->childCount(); ++j) {
            const QTreeWidgetItem* item = active_->topLevelItem(g)->child(j);
            const int i = item->data(0, IdRole).isValid() ? item->data(0, IdRole).toInt() : -1;
            if (auto* window = detachedOf(item); window && window->page())
                add(window->page(), tr("%1 (detached)").arg(window->title), false, [window = QPointer<DetachedWindow>(window)] {
                    if (!window || !window->page()) return;
                    window->raise();
                    window->activateWindow();
                    window->page()->setFocus();
                });
            else if (tabs_->widget(i))
                add(tabs_->widget(i), tabs_->tabText(i), i == tabs_->currentIndex(), [this, page = QPointer<QWidget>(tabs_->widget(i))] {
                    if (!page) return;
                    tabs_->setCurrentIndex(tabs_->indexOf(page));
                    if (RemoteView* view = currentView()) view->setFocus();
                    else if (QWidget* shown = tabPage()) shown->setFocus(); // a split's current pane, a terminal
                });
        }
    if (sessionsMenu_->isEmpty()) sessionsMenu_->addAction(tr("No tabs"))->setEnabled(false);
    sessionsMenu_->addSeparator();
    QMenu* spaces = sessionsMenu_->addMenu(icons::lucide("layout-template"), tr("&Workspaces"));
    spaces->addAction(icons::lucide("save"), tr("&Save Tabs as Workspace…"), this, &MainWindow::saveWorkspace);
    const QJsonArray list = workspaces(settings_);
    if (!list.isEmpty()) spaces->addSeparator();
    for (const QJsonValue& w : list) {
        const QString name = w["name"].toString();
        spaces->addAction(tr("Open %1").arg(name), this, [this, name] { openWorkspace(name); })
            ->setToolTip(tr("%n tab(s)", nullptr, int(w["tabs"].toArray().size())));
    }
    if (list.isEmpty()) return;
    QMenu* remove = spaces->addMenu(icons::lucide("trash"), tr("&Delete"));
    for (const QJsonValue& w : list)
        remove->addAction(w["name"].toString(), this, [this, name = w["name"].toString()] {
            QJsonArray kept;
            for (const QJsonValue& v : workspaces(settings_))
                if (v["name"].toString() != name) kept << v;
            settings_->setValue(QStringLiteral("workspaces/list"), QJsonDocument(kept).toJson(QJsonDocument::Compact));
        });
}

void MainWindow::showView(QWidget* page, bool on)
{
    const int index = views_->indexOf(page);
    activityBar_->setViewHidden(index, !on);
    if (!on && views_->currentIndex() == index) setSidebar(sidebarMode_ == SidebarMode::Docked ? SidebarMode::Docked : SidebarMode::Collapsed, 0);
    QStringList hidden = settings_->value(QStringLiteral("window/hiddenViews")).toStringList();
    hidden.removeAll(page->objectName());
    if (!on) hidden << page->objectName();
    settings_->setValue(QStringLiteral("window/hiddenViews"), hidden);
}

void MainWindow::setSidebar(SidebarMode mode, int view)
{
    if (sidebarMode_ == SidebarMode::Docked && views_->isVisible() && views_->parentWidget() == splitter_)
        panelWidth_ = views_->width();
    if (view >= 0) views_->setCurrentIndex(view);
    const bool floating = views_->parentWidget() != splitter_;
    if (mode == SidebarMode::Overlay && !floating) {
        views_->setParent(body_);
        views_->setContentsMargins(0, 0, 1, 0); // room for its border
        qApp->installEventFilter(this);
    } else if (mode != SidebarMode::Overlay && floating) {
        qApp->removeEventFilter(this);
        views_->setContentsMargins(0, 0, 0, 0);
        splitter_->insertWidget(0, views_);
    }
    const bool docking = mode == SidebarMode::Docked && sidebarMode_ != SidebarMode::Docked;
    sidebarMode_ = mode;
    activityBar_->setCurrent(mode == SidebarMode::Collapsed ? -1 : views_->currentIndex());
    activityBar_->update();
    applySidebarLayout();
    if (docking) splitter_->setSizes({panelWidth_, std::max(0, splitter_->width() - panelWidth_ - splitter_->handleWidth())});
}

void MainWindow::applySidebarLayout()
{
    const bool shown = sidebarAction_->isChecked() && !isFullScreen();
    activityBar_->setVisible(shown);
    views_->setVisible(shown && sidebarMode_ != SidebarMode::Collapsed);
    overlayGrip_->setVisible(views_->isVisible() && sidebarMode_ == SidebarMode::Overlay);
    if (sidebarMode_ == SidebarMode::Overlay) {
        const int top = body_->layout()->contentsMargins().top();
        views_->setGeometry(activityBar_->width(), top, std::min(panelWidth_, body_->width() - activityBar_->width()), body_->height() - top);
        views_->raise();
        overlayGrip_->setGeometry(views_->geometry().right() - 2, top, 5, views_->height());
        overlayGrip_->raise();
    }
    if (isVisible()) applySidebar();
}

QMenu* MainWindow::createPopupMenu()
{
    auto* menu = new QMenu(this);
    menu->addActions({toolBarAction_, tabBarAction_, statusBarAction_});
    menu->addSeparator();
    menu->addAction(sidebarAction_);
    menu->addActions(viewToggles_);
    return menu;
}

void MainWindow::applyToolBarStyle()
{
    const QString key = settings_->value(QStringLiteral("view/toolBarStyle")).toString();
    const auto style = key == QLatin1String("iconAndText") ? Qt::ToolButtonTextUnderIcon
                       : key == QLatin1String("text")      ? Qt::ToolButtonTextOnly
                                                           : Qt::ToolButtonIconOnly;
    for (QWidget* top : QApplication::topLevelWidgets())
        for (QToolBar* bar : top->findChildren<QToolBar*>())
            if (bar->property("capsules").toBool()) bar->setToolButtonStyle(style);
}

void MainWindow::applyFullScreen(bool on)
{
    menuBar()->setVisible(!on);
    for (auto [w, shown] : std::initializer_list<std::pair<QWidget*, QAction*>>{
             {status_, statusBarAction_},
             {tabs_->tabBar(), tabBarAction_}})
        w->setVisible(!on && shown->isChecked());
    if (on && sidebarMode_ == SidebarMode::Overlay) setSidebar(SidebarMode::Collapsed, -1);
    body_->layout()->setContentsMargins(0, on ? 0 : 1, 0, 0);
    applySidebarLayout();
    fullScreenAction_->setText(on ? tr("Leave &Full Screen Mode") : tr("Switch to &Full Screen Mode"));
    fullScreenAction_->setIconText(on ? tr("Leave Full Screen") : tr("Full Screen"));
    fullScreenAction_->setIcon(icons::lucide(on ? "minimize" : "maximize"));
    if (auto* guest = qobject_cast<GuestTab*>(tabPage())) guest->setFullScreen(on);
    if (on) {
        fullScreenPoll_.start();
    } else {
        fullScreenPoll_.stop();
        fullScreenBar_->hide();
    }
    updateSessionActions();
    if (isVisible()) applySidebar();
}
