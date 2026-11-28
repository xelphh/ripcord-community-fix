//~ Screenshare window (Qt)
#define NOMINMAX
#include <windows.h>
#include <dwmapi.h>
#include <QtCore/QTimer>
#include <QtGui/QKeyEvent>
#include <QtGui/QPainter>
#include <QtWidgets/QApplication>
#include <QtWidgets/QBoxLayout>
#include <QtWidgets/QComboBox>
#include <QtWidgets/QDesktopWidget>
#include <QtWidgets/QDialog>
#include <QtWidgets/QLabel>
#include <QtWidgets/QListWidget>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QTabWidget>
extern "C" {
unsigned char ss_api_in_voice(void);
unsigned char ss_api_active(void);
unsigned char ss_api_start(unsigned kind, void* window, const RECT* screen, const wchar_t* name, unsigned height, unsigned fps, unsigned quality);
void          ss_api_stop(void);
unsigned char ss_api_muted(void);
void          ss_api_toggle_mute(void);
void          ss_api_tick(void);
void          ss_api_status(wchar_t* out, unsigned count);
}
void* operator new(size_t size) {
    return HeapAlloc(GetProcessHeap(), 0, size);
}
void operator delete(void* pointer) noexcept {
    HeapFree(GetProcessHeap(), 0, pointer);
}
void operator delete(void* pointer, size_t) noexcept {
    HeapFree(GetProcessHeap(), 0, pointer);
}
namespace {
enum {
    SsKind_Application = 1,
    SsKind_Screen      = 2,
};
const unsigned HEIGHTS[]       = { 480, 720, 1080, 1440 };
const unsigned FRAME_RATES[]   = { 30, 60 };
const int      REFRESH_MS      = 500;
const int      MAX_WORKERS     = 4;
const int      MIN_WINDOW_SIZE = 64;
const long     BIG_WINDOW_AREA = 4 * 1000 * 1000;
const QSize    THUMBNAIL_SIZE(224, 126);
const QSize    CELL_SIZE(244, 168);
struct Source {
    unsigned kind;
    HWND     window;
    RECT     screen;
    wchar_t  name[160];
};
volatile LONG    g_generation;
CRITICAL_SECTION g_big_window;
struct ThumbnailEvent : QEvent {
    static const Type type = User;
    ThumbnailEvent(LONG generation, int index, const QImage& image) : QEvent(type), generation(generation), index(index), image(image) {}
    LONG   generation;
    int    index;
    QImage image;
};
//~ Previews
HBITMAP create_dib(HDC dc, int width, int height, void** bits) {
    BITMAPINFO info = {};
    info.bmiHeader  = {
        sizeof info.bmiHeader,
        width,
        -height,
        1,
        32,
        BI_RGB,
    };
    return CreateDIBSection(dc, &info, DIB_RGB_COLORS, bits, nullptr, 0);
}
QImage capture(const Source& source) {
    RECT rect = source.screen;
    if (source.kind == SsKind_Application &&
        (IsHungAppWindow(source.window) || IsIconic(source.window) || !GetWindowRect(source.window, &rect))) {
        return QImage();
    }
    int width  = rect.right - rect.left;
    int height = rect.bottom - rect.top;
    if (width <= 0 || height <= 0) {
        return QImage();
    }
    int target_w = THUMBNAIL_SIZE.width();
    int target_h = THUMBNAIL_SIZE.height();
    int fit_w    = target_w;
    int fit_h    = (int) ((long long) height * target_w / width);
    if (fit_h > target_h) {
        fit_h = target_h;
        fit_w = (int) ((long long) width * target_h / height);
    }
    HDC     screen     = GetDC(nullptr);
    HDC     small_dc   = CreateCompatibleDC(screen);
    void*   small_bits = nullptr;
    HBITMAP small_bmp  = create_dib(screen, target_w, target_h, &small_bits);
    HGDIOBJ small_old  = SelectObject(small_dc, small_bmp);
    SetStretchBltMode(small_dc, HALFTONE);
    SetBrushOrgEx(small_dc, 0, 0, nullptr);
    RECT whole = {
        0,
        0,
        target_w,
        target_h,
    };
    FillRect(small_dc, &whole, (HBRUSH) GetStockObject(BLACK_BRUSH));
    int  x = (target_w - fit_w) / 2;
    int  y = (target_h - fit_h) / 2;
    bool drawn;
    if (source.kind == SsKind_Screen) {
        drawn = StretchBlt(small_dc, x, y, fit_w, fit_h, screen, rect.left, rect.top, width, height, SRCCOPY | CAPTUREBLT);
    } else {
        bool big = (long long) width * height > BIG_WINDOW_AREA;
        if (big) {
            EnterCriticalSection(&g_big_window);
        }
        HDC     full_dc   = CreateCompatibleDC(screen);
        void*   full_bits = nullptr;
        HBITMAP full_bmp  = create_dib(screen, width, height, &full_bits);
        HGDIOBJ full_old  = SelectObject(full_dc, full_bmp);
        drawn             = PrintWindow(source.window, full_dc, 2 /* PW_RENDERFULLCONTENT */) &&
                            StretchBlt(small_dc, x, y, fit_w, fit_h, full_dc, 0, 0, width, height, SRCCOPY);
        SelectObject(full_dc, full_old);
        DeleteObject(full_bmp);
        DeleteDC(full_dc);
        if (big) {
            LeaveCriticalSection(&g_big_window);
        }
    }
    QImage image;
    if (drawn) {
        image = QImage((const uchar*) small_bits, target_w, target_h, target_w * 4, QImage::Format_RGB32).copy();
    }
    SelectObject(small_dc, small_old);
    DeleteObject(small_bmp);
    DeleteDC(small_dc);
    ReleaseDC(nullptr, screen);
    return image;
}
struct Batch {
    QObject*      target;
    LONG          generation;
    int           count;
    Source*       sources;
    volatile LONG next, workers;
};
DWORD WINAPI thumbnail_worker(LPVOID param) {
    Batch* batch = (Batch*) param;
    while (1) {
        int index = (int) InterlockedIncrement(&batch->next) - 1;
        if (index >= batch->count || batch->generation != g_generation) {
            break;
        }
        QImage image = capture(batch->sources[index]);
        if (!image.isNull() && batch->generation == g_generation) {
            QCoreApplication::postEvent(batch->target, new ThumbnailEvent(batch->generation, index, image));
        }
    }
    if (InterlockedDecrement(&batch->workers) == 0) {
        delete[] batch->sources;
        delete batch;
    }
    return 0;
}
//~ Window
class ShareWindow : public QDialog {
   public:
    ShareWindow() : QDialog(nullptr, Qt::Dialog | Qt::WindowCloseButtonHint) {
        InitializeCriticalSection(&g_big_window);
        setWindowTitle("Screenshare");
        resize(780, 560);
        placeholder = QPixmap(THUMBNAIL_SIZE);
        placeholder.fill(QColor(32, 32, 32));
        QPainter painter(&placeholder);
        painter.setPen(QColor(140, 140, 140));
        painter.drawText(QRect(QPoint(0, 0), THUMBNAIL_SIZE), Qt::AlignCenter, "No preview");
        QVBoxLayout* layout = new QVBoxLayout(this);
        layout->addWidget(tabs = new QTabWidget);
        tabs->addTab(applications = new_list(), "Applications");
        tabs->addTab(screens = new_list(), "Screens");
        QHBoxLayout* options = new QHBoxLayout;
        auto         combo   = [options](const QStringList& items) { QComboBox* box = new QComboBox; options->addWidget(box); box->addItems(items); box->setCurrentIndex(1); return box; };
        height               = combo(QStringList() << "480p" << "720p" << "1080p" << "1440p");
        fps                  = combo(QStringList() << "30 fps" << "60 fps");
        quality              = combo(QStringList() << "Low quality" << "Balanced" << "High quality");
        layout->addLayout(options);
        layout->addWidget(status = new QLabel);
        status->setWordWrap(true);
        QHBoxLayout* buttons = new QHBoxLayout;
        buttons->addWidget(go = new QPushButton("Go Live"));
        buttons->addWidget(mute = new QPushButton("Mute audio"));
        buttons->addWidget(refresh = new QPushButton("Refresh"));
        layout->addLayout(buttons);
        connect(go, &QPushButton::clicked, this, [this] { toggle_sharing(); });
        connect(mute, &QPushButton::clicked, this, [this] {
            ss_api_toggle_mute();
            update_state();
        });
        connect(refresh, &QPushButton::clicked, this, [this] { reload(); });
        for (QListWidget* list : { applications, screens }) {
            connect(list, &QListWidget::itemSelectionChanged, this, [this] { update_state(); });
            connect(list, &QListWidget::itemDoubleClicked, this, [this] { toggle_sharing(); });
        }
        connect(tabs, &QTabWidget::currentChanged, this, [this] { update_state(); });
        qApp->installEventFilter(this);
        QTimer* timer = new QTimer(this);
        connect(timer, &QTimer::timeout, this, [this] { update_state(); });
        timer->start(REFRESH_MS);
        update_state();
    }
   protected:
    bool eventFilter(QObject* watched, QEvent* event) override {
        if (event->type() == QEvent::KeyPress) {
            QKeyEvent* key = static_cast<QKeyEvent*>(event);
            if (key->key() == Qt::Key_S && key->modifiers() == (Qt::ControlModifier | Qt::ShiftModifier) && !key->isAutoRepeat()) {
                toggle_window();
                return true;
            }
        }
        return QDialog::eventFilter(watched, event);
    }
    bool event(QEvent* event) override {
        if (event->type() == ThumbnailEvent::type) {
            ThumbnailEvent* thumbnail = static_cast<ThumbnailEvent*>(event);
            if (thumbnail->generation == g_generation && thumbnail->index < items.size()) {
                items[thumbnail->index]->setIcon(QIcon(QPixmap::fromImage(thumbnail->image)));
            }
            return true;
        }
        return QDialog::event(event);
    }
    void hideEvent(QHideEvent* event) override {
        discard();
        QDialog::hideEvent(event);
    }
   private:
    QTabWidget*               tabs;
    QListWidget *             applications, *screens;
    QComboBox *               height, *fps, *quality;
    QLabel*                   status;
    QPushButton *             go, *mute, *refresh;
    QPixmap                   placeholder;
    int                       screen_count = 0;
    QVector<Source>           sources;
    QVector<QListWidgetItem*> items;
    static QListWidget* new_list() {
        QListWidget* list = new QListWidget;
        list->setViewMode(QListView::IconMode);
        list->setIconSize(THUMBNAIL_SIZE);
        list->setGridSize(CELL_SIZE);
        list->setResizeMode(QListView::Adjust);
        list->setMovement(QListView::Static);
        list->setWrapping(true);
        return list;
    }
    void discard() {
        InterlockedIncrement(&g_generation);
        applications->clear();
        screens->clear();
        sources.clear();
        items.clear();
    }
    void add(const Source& source) {
        QListWidget* list = source.kind == SsKind_Application ? applications : screens;
        QString      name = QString::fromWCharArray(source.name);
        list->addItem(list->fontMetrics().elidedText(name, Qt::ElideMiddle, THUMBNAIL_SIZE.width()));
        QListWidgetItem* item = list->item(list->count() - 1);
        item->setIcon(QIcon(placeholder));
        item->setToolTip(name);
        item->setData(Qt::UserRole, sources.size());
        items.append(item);
        sources.append(source);
    }
    const Source* selected() {
        QListWidgetItem* item  = static_cast<QListWidget*>(tabs->currentWidget())->currentItem();
        int              index = item ? item->data(Qt::UserRole).toInt() : -1;
        return index >= 0 && index < sources.size() ? &sources[index] : nullptr;
    }
    void reload() {
        discard();
        screen_count = 0;
        struct Context {
            ShareWindow* self;
            HWND         own;
        } context = {
            this,
            (HWND) winId(),
        };
        EnumWindows(
            [](HWND window, LPARAM param) -> BOOL {
                Context* context = (Context*) param;
                DWORD    cloaked = 0;
                DwmGetWindowAttribute(window, 14 /* DWMWA_CLOAKED */, &cloaked, sizeof cloaked);
                LONG style  = GetWindowLongW(window, GWL_EXSTYLE);
                bool listed = style & WS_EX_APPWINDOW;
                RECT rect   = {};
                GetWindowRect(window, &rect);
                bool big_enough = IsIconic(window) || (rect.right - rect.left >= MIN_WINDOW_SIZE && rect.bottom - rect.top >= MIN_WINDOW_SIZE);
                if (window == context->own || !IsWindowVisible(window) || cloaked || !big_enough || (GetWindow(window, GW_OWNER) && !listed) ||
                    ((style & WS_EX_TOOLWINDOW) && !listed)) {
                    return TRUE;
                }
                Source source = {
                    SsKind_Application,
                    window,
                };
                if (GetWindowTextW(window, source.name, 160) > 0) {
                    context->self->add(source);
                }
                return TRUE;
            },
            (LPARAM) &context);
        EnumDisplayMonitors(
            nullptr, nullptr,
            [](HMONITOR monitor, HDC, LPRECT rect, LPARAM param) -> BOOL {
                ShareWindow* self   = (ShareWindow*) param;
                Source       source = {
                    SsKind_Screen,
                    nullptr,
                    *rect,
                };
                MONITORINFO info = {
                    sizeof info,
                };
                GetMonitorInfoW(monitor, &info);
                swprintf(source.name, 160, L"Screen %d%ls: %ldx%ld", ++self->screen_count, info.dwFlags & MONITORINFOF_PRIMARY ? L" (main)" : L"",
                         rect->right - rect->left, rect->bottom - rect->top);
                self->add(source);
                return TRUE;
            },
            (LPARAM) this);
        start_previews();
    }
    void start_previews() {
        SYSTEM_INFO system;
        GetSystemInfo(&system);
        int workers  = (int) system.dwNumberOfProcessors / 2;
        workers      = workers < 1 ? 1 : workers > MAX_WORKERS ? MAX_WORKERS
                                                               : workers;
        Batch* batch = new Batch{
            this,
            g_generation,
            (int) sources.size(),
            new Source[sources.size()],
            0,
            workers,
        };
        for (int i = 0; i < batch->count; ++i) {
            batch->sources[i] = sources[i];
        }
        for (int i = 0; i < workers; ++i) {
            HANDLE thread = CreateThread(nullptr, 0, thumbnail_worker, batch, 0, nullptr);
            if (thread) {
                SetThreadPriority(thread, THREAD_PRIORITY_BELOW_NORMAL);
                CloseHandle(thread);
            } else if (InterlockedDecrement(&batch->workers) == 0) {
                delete[] batch->sources;
                delete batch;
                break;
            }
        }
    }
    void toggle_sharing() {
        if (ss_api_active()) {
            ss_api_stop();
        } else if (const Source* source = selected()) {
            QApplication::setOverrideCursor(Qt::WaitCursor);
            ss_api_start(source->kind, source->window, &source->screen, source->name, HEIGHTS[height->currentIndex()],
                         FRAME_RATES[fps->currentIndex()], (unsigned) quality->currentIndex());
            QApplication::restoreOverrideCursor();
        }
        update_state();
    }
    void toggle_window() {
        if (isVisible()) {
            hide();
        } else {
            show();
            update_state();
            raise();
            activateWindow();
            move(QApplication::desktop()->availableGeometry(this).center() - rect().center());
            QTimer::singleShot(0, this, [this] { reload(); });
        }
    }
    void update_state() {
        ss_api_tick();
        if (!isVisible()) {
            return;
        }
        bool active = ss_api_active();
        go->setText(active ? "Stop sharing" : "Go Live");
        go->setEnabled(active || (selected() && ss_api_in_voice()));
        mute->setVisible(active);
        mute->setText(ss_api_muted() ? "Unmute audio" : "Mute audio");
        for (QWidget* widget : QList<QWidget*>{ tabs, height, fps, quality, refresh }) {
            widget->setEnabled(!active);
        }
        wchar_t text[256];
        ss_api_status(text, 256);
        status->setText(QString::fromWCharArray(text));
    }
};
class Starter : public QObject {
   public:
    static const QEvent::Type type = QEvent::User;
   protected:
    bool event(QEvent* event) override {
        if (event->type() == type) {
            new ShareWindow;
            return true;
        }
        return QObject::event(event);
    }
};
}  // namespace
extern "C" void ss_ui_init(void) {
    Starter* starter = new Starter;
    QCoreApplication::postEvent(starter, new QEvent(Starter::type));
}
