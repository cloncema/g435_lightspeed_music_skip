// g435_media.cpp — переключение треков двойным нажатием кнопок громкости
// Logitech G435 (режим LIGHTSPEED) в Windows.
//
//   громкость ↑ ↑  -> следующий трек
//   громкость ↓ ↓  -> предыдущий трек
//   одиночное нажатие -> обычное изменение громкости (через окно ожидания)
//
// G435 в LIGHTSPEED отправляет обычные клавиши громкости Windows.
// Программа ставит низкоуровневый хук клавиатуры, запоминает первое нажатие
// и ждёт второго:
//   * второе такое же нажатие в пределах окна — переключаем трек напрямую
//     в активной медиасессии Windows (SMTC), чтобы команда ушла ровно одному
//     плееру и ровно на один трек;
//   * второго нет — шлём обычную клавишу громкости.
// Поэтому при переключении трека громкость не меняется.
//
// На 100% прошивка G435 перестаёт отправлять «громкость ↑» (слышен только
// писк). Поэтому программа через Core Audio держит громкость G435 на шаг
// ниже максимума (174/175, −0.375 дБ; в Windows это 98%) и возвращает её
// туда после каждого шага вверх. Так ↑ всегда доходит до хука, и ↑↑ работает
// наверху. Флаг --no-guard этот обход отключает.
//
// Сборка (MinGW-w64):
//   g++ -std=c++17 -Os -mwindows -static -s -fno-exceptions -fno-rtti -fno-unwind-tables -fno-asynchronous-unwind-tables -fno-ident -ffunction-sections -fdata-sections -Wl,--gc-sections -o g435_media.exe g435_media.cpp -luser32 -lshell32 -ladvapi32 -lole32 -luuid
// MSVC:
//   cl /EHsc /O1 /utf-8 g435_media.cpp /link /SUBSYSTEM:WINDOWS user32.lib shell32.lib advapi32.lib ole32.lib

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define UNICODE
#define _UNICODE
#include <windows.h>
#include <shellapi.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <endpointvolume.h>
#include <functiondiscoverykeys_devpkey.h>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <cwctype>

namespace {

constexpr int kDefaultWindowMs = 400;      // окно двойного нажатия по умолчанию
constexpr int kMinWindowMs = 100;
constexpr int kMaxWindowMs = 2000;
constexpr ULONGLONG kBounceMs = 50;        // более быстрое повторное нажатие — дребезг
constexpr ULONGLONG kStaleKeyMs = 3000;    // сброс, если keyup потерялся

constexpr int kDirDown = 0;
constexpr int kDirUp = 1;

// Обход блокировки «громкость ↑» на 100%.
// В Windows 0.98 — шаг 49 (−0.303 дБ), 0.99 и 1.0 — шаг 50 (0 дБ, максимум).
// Всё, что выше 0.985, возвращаем на −0.375 дБ — на один шаг G435 ниже максимума.
constexpr float kGuardThreshold = 0.985f;
constexpr float kGuardLevelDb = -0.375f;
constexpr DWORD kGuardPollMs = 100;

// Метка наших собственных клавиш громкости: хук пропускает их к Windows.
// Синтезированные клавиши с другой меткой (или без неё) считаются обычными —
// так программу можно проверять без физических кнопок.
constexpr ULONG_PTR kInjectTag = static_cast<ULONG_PTR>(0x473433354D454449ULL); // "G435MEDI"

enum Action : unsigned char {
    ACT_VOLUME_DOWN = 0,
    ACT_VOLUME_UP = 1,
    ACT_PREV_TRACK = 2,
    ACT_NEXT_TRACK = 3,
};

constexpr UINT kTrayMsg = WM_APP + 1;
constexpr UINT kSendMsg = WM_APP + 2;
constexpr UINT_PTR kPendingTimer = 1;

constexpr UINT IDM_AUTOSTART = 40001;
constexpr UINT IDM_ABOUT = 40002;
constexpr UINT IDM_EXIT = 40003;

const wchar_t kWndClass[] = L"G435MediaKeysHiddenWindow";
const wchar_t kAppTitle[] = L"G435 Media Keys";
const wchar_t kMutexName[] = L"Local\\G435MediaKeys_SingleInstance";
const wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
const wchar_t kRunValue[] = L"G435MediaKeys";
const wchar_t kTrayTip[] =
    L"G435: 2× громкость ↑ — следующий трек, 2× громкость ↓ — предыдущий";

const wchar_t kAboutFormat[] =
    L"G435 Media Keys\n\n"
    L"Двойное нажатие кнопок громкости:\n"
    L"  громкость ↑ ↑  — следующий трек\n"
    L"  громкость ↓ ↓  — предыдущий трек\n\n"
    L"Одиночное нажатие меняет громкость как обычно — примерно через %u мс.\n"
    L"При переключении трека громкость не меняется: команда идёт напрямую\n"
    L"активному плееру (медиасессия Windows), а не всем программам сразу.\n\n"
    L"G435 в режиме LIGHTSPEED отправляет обычные клавиши громкости Windows,\n"
    L"поэтому двойное нажатие громкости на другой клавиатуре тоже переключит трек.\n\n"
    L"Значок в трее: правый клик — меню, двойной клик — эта справка.";

const wchar_t kAboutGuardOn[] =
    L"\n\nНа 100% прошивка G435 перестаёт посылать «громкость ↑» (слышен только\n"
    L"писк). Поэтому программа держит громкость G435 на шаг ниже 100%\n"
    L"(−0,375 дБ; в микшере Windows это 98%, на слух неотличимо от 100%).\n"
    L"Так ↑ всегда доходит до Windows, и ↑↑ работает на максимальной громкости.";

const wchar_t kAboutGuardOff[] =
    L"\n\nОбход блокировки ↑ на 100% отключён (--no-guard): на 100% прошивка G435\n"
    L"не посылает «громкость ↑», поэтому ↑↑ там работать не будет.";

const wchar_t kAboutGuardFailed[] =
    L"\n\nКонтроль громкости G435 запустить не удалось, поэтому на 100% прошивка\n"
    L"G435 не посылает «громкость ↑» и ↑↑ там работать не будет.";

const wchar_t kHelpText[] =
    L"G435 Media Keys\n\n"
    L"Двойное нажатие кнопок громкости:\n"
    L"  ↑ ↑ — следующий трек\n"
    L"  ↓ ↓ — предыдущий трек\n"
    L"Одиночное нажатие — громкость (с задержкой).\n"
    L"Треки переключаются напрямую в активной медиасессии Windows.\n\n"
    L"На 100% прошивка G435 не посылает «громкость ↑», поэтому программа\n"
    L"держит громкость G435 на шаг ниже 100% (98%, −0,375 дБ).\n\n"
    L"Параметры:\n"
    L"  --window <мс>   окно двойного нажатия, 100..2000 (по умолчанию 400)\n"
    L"  --no-guard      не удерживать громкость G435 ниже 100%\n"
    L"                  (тогда ↑↑ на 100% переключать трек не будет)\n"
    L"  --help          эта справка";

// ---------------------------------------------------------------------------
// Глобальные переменные. Хук WH_KEYBOARD_LL вызывается в главном потоке
// (там, где установлен и где крутится цикл сообщений), поэтому состояние
// нажатий меняется только из главного потока и блокировки не нужны.

int g_windowMs = kDefaultWindowMs;
bool g_guardEnabled = true;
bool g_guardActive = false;

HINSTANCE g_inst = nullptr;
HHOOK g_hook = nullptr;
HWND g_hwnd = nullptr;
HANDLE g_instanceMutex = nullptr;
bool g_trayAdded = false;
UINT g_taskbarCreatedMsg = 0;

HANDLE g_guardThread = nullptr;
HANDLE g_guardQuit = nullptr;   // ручной сброс: завершение потока
HANDLE g_guardReady = nullptr;  // первый проход выполнен

bool g_keyDown[2] = {};
bool g_trackSwitched[2] = {};   // эта серия уже переключила трек — автоповторы не нужны
ULONGLONG g_keyDownAt[2] = {};

bool g_pending = false;         // первое нажатие ждёт решения
int g_pendingDir = kDirUp;
ULONGLONG g_pendingAt = 0;

// ---------------------------------------------------------------------------
// Отправка клавиш и переключение трека через медиасессию Windows (SMTC).
//
// Медиаклавиша, отправленная через SendInput, глобальная: её получают все
// программы и вкладки, которые слушают мультимедиа-клавиши, поэтому трек
// может перескочить через один. Вместо этого программа сама обращается к
// медиасессии Windows (Windows.Media.Control) и вызывает у неё
// TrySkipNext / TrySkipPrevious: команда уходит ровно одному плееру и
// переключает ровно один трек. Если активной сессии нет или плеер не умеет
// переключать, остаётся запасной вариант — обычная медиаклавиша.
//
// WinRT вызывается напрямую через COM-интерфейсы (без заголовков C++/WinRT),
// а combase.dll подгружается во время работы — новых зависимостей у exe нет.

typedef HRESULT (WINAPI *RoInitializeFn)(int);
typedef void (WINAPI *RoUninitializeFn)();
typedef HRESULT (WINAPI *RoGetActivationFactoryFn)(void*, REFIID, void**);
typedef HRESULT (WINAPI *WindowsCreateStringFn)(LPCWSTR, UINT32, void**);
typedef HRESULT (WINAPI *WindowsDeleteStringFn)(void*);

typedef ULONG (STDMETHODCALLTYPE *ReleaseFn)(void*);
typedef HRESULT (STDMETHODCALLTYPE *QueryInterfaceFn)(void*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE *GetAsyncStatusFn)(void*, int*);
typedef HRESULT (STDMETHODCALLTYPE *GetResultsPtrFn)(void*, void**);
typedef HRESULT (STDMETHODCALLTYPE *GetResultsBoolFn)(void*, unsigned char*);
typedef HRESULT (STDMETHODCALLTYPE *RequestAsyncFn)(void*, void**);
typedef HRESULT (STDMETHODCALLTYPE *GetCurrentSessionFn)(void*, void**);
typedef HRESULT (STDMETHODCALLTYPE *GetSessionsFn)(void*, void**);
typedef HRESULT (STDMETHODCALLTYPE *GetVectorSizeFn)(void*, UINT32*);
typedef HRESULT (STDMETHODCALLTYPE *GetVectorAtFn)(void*, UINT32, void**);
typedef HRESULT (STDMETHODCALLTYPE *GetPlaybackInfoFn)(void*, void**);
typedef HRESULT (STDMETHODCALLTYPE *GetPlaybackStatusFn)(void*, int*);
typedef HRESULT (STDMETHODCALLTYPE *TrySkipFn)(void*, void**);

// IGlobalSystemMediaTransportControlsSessionManagerStatics
const GUID kSmtcStaticsIid = {0x2050c4ee, 0x11a0, 0x57de,
                              {0xae, 0xd7, 0xc9, 0x7c, 0x70, 0x33, 0x82, 0x45}};
// IAsyncInfo
const GUID kAsyncInfoIid = {0x00000036, 0x0000, 0x0000,
                            {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};

const wchar_t kSmtcManagerClass[] =
    L"Windows.Media.Control.GlobalSystemMediaTransportControlsSessionManager";

struct WinRtApi {
    HMODULE combase;
    RoInitializeFn roInitialize;
    RoUninitializeFn roUninitialize;
    RoGetActivationFactoryFn getActivationFactory;
    WindowsCreateStringFn createString;
    WindowsDeleteStringFn deleteString;
};

// GetProcAddress возвращает FARPROC, а нам нужны указатели на функции с другой
// сигнатурой; memcpy переносит адрес без предупреждений компилятора.
template <class Fn>
Fn LoadProc(HMODULE module, const char* name) {
    const FARPROC proc = GetProcAddress(module, name);
    Fn fn = nullptr;
    static_assert(sizeof(fn) == sizeof(proc), "function pointer size");
    memcpy(&fn, &proc, sizeof(fn));
    return fn;
}

bool LoadWinRtApi(WinRtApi& api) {
    api.combase = GetModuleHandleW(L"combase.dll");
    if (!api.combase) api.combase = LoadLibraryW(L"combase.dll");
    if (!api.combase) return false;
    api.roInitialize = LoadProc<RoInitializeFn>(api.combase, "RoInitialize");
    api.roUninitialize = LoadProc<RoUninitializeFn>(api.combase, "RoUninitialize");
    api.getActivationFactory =
        LoadProc<RoGetActivationFactoryFn>(api.combase, "RoGetActivationFactory");
    api.createString = LoadProc<WindowsCreateStringFn>(api.combase, "WindowsCreateString");
    api.deleteString = LoadProc<WindowsDeleteStringFn>(api.combase, "WindowsDeleteString");
    return api.roInitialize && api.roUninitialize && api.getActivationFactory &&
           api.createString && api.deleteString;
}

template <class Fn>
Fn VtableFn(void* object, int index) {
    return reinterpret_cast<Fn>((*reinterpret_cast<void***>(object))[index]);
}

void ReleaseCom(void* object) {
    if (object) VtableFn<ReleaseFn>(object, 2)(object);
}

enum class AsyncWait { Completed, Failed, Pending };

AsyncWait WaitForAsync(void* operation, DWORD timeoutMs) {
    void* info = nullptr;
    if (FAILED(VtableFn<QueryInterfaceFn>(operation, 0)(operation, kAsyncInfoIid, &info)) || !info)
        return AsyncWait::Failed;

    AsyncWait result = AsyncWait::Pending;
    const ULONGLONG end = GetTickCount64() + timeoutMs;
    for (;;) {
        int status = -1;
        if (FAILED(VtableFn<GetAsyncStatusFn>(info, 7)(info, &status))) {
            result = AsyncWait::Failed;
            break;
        }
        if (status == 1) {          // Completed
            result = AsyncWait::Completed;
            break;
        }
        if (status != 0) {          // Canceled или Error
            result = AsyncWait::Failed;
            break;
        }
        if (GetTickCount64() >= end) break;  // всё ещё выполняется
        Sleep(2);
    }
    ReleaseCom(info);
    return result;
}

void* RequestSmtcManager(const WinRtApi& api) {
    void* hstring = nullptr;
    if (FAILED(api.createString(kSmtcManagerClass,
                                static_cast<UINT32>(wcslen(kSmtcManagerClass)), &hstring)) ||
        !hstring) {
        return nullptr;
    }

    void* factory = nullptr;
    const HRESULT factoryHr = api.getActivationFactory(hstring, kSmtcStaticsIid, &factory);
    api.deleteString(hstring);
    if (FAILED(factoryHr) || !factory) return nullptr;

    void* operation = nullptr;
    const HRESULT requestHr = VtableFn<RequestAsyncFn>(factory, 6)(factory, &operation);
    ReleaseCom(factory);
    if (FAILED(requestHr) || !operation) return nullptr;

    void* manager = nullptr;
    if (WaitForAsync(operation, 1500) == AsyncWait::Completed) {
        if (FAILED(VtableFn<GetResultsPtrFn>(operation, 8)(operation, &manager))) manager = nullptr;
    }
    ReleaseCom(operation);
    return manager;
}

int SessionPlaybackStatus(void* session) {
    void* info = nullptr;
    if (FAILED(VtableFn<GetPlaybackInfoFn>(session, 9)(session, &info)) || !info) return -1;
    int status = -1;
    VtableFn<GetPlaybackStatusFn>(info, 7)(info, &status);
    ReleaseCom(info);
    return status;
}

// Выбираем сессию так же, как это делает Windows для кнопок на панели задач:
// текущая сессия, если она играет; иначе первая играющая; иначе текущая.
void* PickSmtcSession(void* manager) {
    void* current = nullptr;
    if (FAILED(VtableFn<GetCurrentSessionFn>(manager, 6)(manager, &current))) current = nullptr;
    if (current && SessionPlaybackStatus(current) == 4) return current;  // 4 — Playing

    void* playing = nullptr;
    void* views = nullptr;
    if (SUCCEEDED(VtableFn<GetSessionsFn>(manager, 7)(manager, &views)) && views) {
        UINT32 count = 0;
        VtableFn<GetVectorSizeFn>(views, 7)(views, &count);
        for (UINT32 i = 0; i < count; ++i) {
            void* session = nullptr;
            if (FAILED(VtableFn<GetVectorAtFn>(views, 6)(views, i, &session)) || !session) continue;
            if (!playing && SessionPlaybackStatus(session) == 4) {
                playing = session;
            } else {
                ReleaseCom(session);
            }
        }
        ReleaseCom(views);
    }

    if (playing) {
        ReleaseCom(current);
        return playing;
    }
    return current;  // может быть nullptr — тогда сработает запасной вариант
}

// true — команда переключения принята плеером (или ещё выполняется);
// false — SMTC недоступен, нужно отправить обычную медиаклавишу.
bool SkipViaSmtc(bool next) {
    WinRtApi api;
    if (!LoadWinRtApi(api)) return false;

    bool skipped = false;
    const HRESULT initHr = api.roInitialize(1);  // RO_INIT_MULTITHREADED
    if (SUCCEEDED(initHr)) {
        void* manager = RequestSmtcManager(api);
        if (manager) {
            void* session = PickSmtcSession(manager);
            if (session) {
                void* operation = nullptr;
                const HRESULT skipHr =
                    VtableFn<TrySkipFn>(session, next ? 16 : 17)(session, &operation);
                if (SUCCEEDED(skipHr) && operation) {
                    const AsyncWait wait = WaitForAsync(operation, 1500);
                    if (wait == AsyncWait::Completed) {
                        unsigned char done = 0;
                        if (SUCCEEDED(VtableFn<GetResultsBoolFn>(operation, 8)(operation, &done)))
                            skipped = done != 0;
                    } else if (wait == AsyncWait::Pending) {
                        // Команда уже отправлена, просто выполняется дольше таймаута.
                        skipped = true;
                    }
                    ReleaseCom(operation);
                }
                ReleaseCom(session);
            }
            ReleaseCom(manager);
        }
        api.roUninitialize();
    }
    return skipped;
}

Action VolumeAction(int dir) {
    return dir == kDirUp ? ACT_VOLUME_UP : ACT_VOLUME_DOWN;
}

void SendAction(Action a);

void SendMediaKey(bool next) {
    const WORD vk = next ? VK_MEDIA_NEXT_TRACK : VK_MEDIA_PREV_TRACK;
    INPUT in[2] = {};
    in[0].type = INPUT_KEYBOARD;
    in[0].ki.wVk = vk;
    in[0].ki.wScan = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
    in[0].ki.dwFlags = KEYEVENTF_EXTENDEDKEY;
    in[1] = in[0];
    in[1].ki.dwFlags = KEYEVENTF_EXTENDEDKEY | KEYEVENTF_KEYUP;
    SendInput(2, in, sizeof(INPUT));
}

// Одновременные переключения выполняем по очереди.
SRWLOCK g_skipLock = SRWLOCK_INIT;

DWORD WINAPI SkipTrackProc(LPVOID param) {
    const bool next = param != nullptr;
    AcquireSRWLockExclusive(&g_skipLock);
    // SMTC недоступен или плеер отказался — переключаем обычной медиаклавишей.
    if (!SkipViaSmtc(next)) SendMediaKey(next);
    ReleaseSRWLockExclusive(&g_skipLock);
    return 0;
}

void SendAction(Action a) {
    if (a == ACT_NEXT_TRACK || a == ACT_PREV_TRACK) {
        // SMTC-вызов может занять до полутора секунд, поэтому не держим окно.
        const bool next = (a == ACT_NEXT_TRACK);
        HANDLE thread = CreateThread(
            nullptr, 0, SkipTrackProc,
            next ? reinterpret_cast<LPVOID>(static_cast<INT_PTR>(1)) : nullptr, 0, nullptr);
        if (thread) {
            CloseHandle(thread);
        } else {
            SendMediaKey(next);
        }
        return;
    }

    const WORD vk = (a == ACT_VOLUME_UP) ? VK_VOLUME_UP : VK_VOLUME_DOWN;
    INPUT in[2] = {};
    in[0].type = INPUT_KEYBOARD;
    in[0].ki.wVk = vk;
    in[0].ki.wScan = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
    in[0].ki.dwFlags = KEYEVENTF_EXTENDEDKEY;
    in[0].ki.dwExtraInfo = kInjectTag;
    in[1] = in[0];
    in[1].ki.dwFlags = KEYEVENTF_EXTENDEDKEY | KEYEVENTF_KEYUP;
    SendInput(2, in, sizeof(INPUT));
}

// Из хука SendInput не вызываем: кладём команду в очередь окна, её обработает
// WndProc уже после выхода из хука.
void PostAction(Action a) {
    PostMessageW(g_hwnd, kSendMsg, static_cast<WPARAM>(a), 0);
}

// ---------------------------------------------------------------------------
// Распознавание одиночного и двойного нажатия

void StartPending(int dir, ULONGLONG now) {
    g_pending = true;
    g_pendingDir = dir;
    g_pendingAt = now;
    SetTimer(g_hwnd, kPendingTimer, static_cast<UINT>(g_windowMs), nullptr);
}

void OnVolumeKeyDown(int dir, ULONGLONG now) {
    if (g_keyDown[dir]) {
        if (now - g_keyDownAt[dir] >= kStaleKeyMs) {
            // keyup потерялся (например, наушники отключились) — считаем новым нажатием
            g_keyDown[dir] = false;
            g_trackSwitched[dir] = false;
        } else {
            // Автоповтор удерживаемой кнопки: каждый повтор — ещё один шаг громкости.
            g_keyDownAt[dir] = now;
            if (!g_trackSwitched[dir] && !(g_pending && g_pendingDir == dir)) {
                PostAction(VolumeAction(dir));
            }
            return;
        }
    }

    g_keyDown[dir] = true;
    g_keyDownAt[dir] = now;
    g_trackSwitched[dir] = false;

    if (g_pending && g_pendingDir == dir) {
        const ULONGLONG gap = now - g_pendingAt;
        if (gap < kBounceMs) {
            // Слишком быстро после первого нажатия — дребезг, ждём дальше.
            return;
        }
        if (gap <= static_cast<ULONGLONG>(g_windowMs)) {
            // Двойное нажатие: оба нажатия «съедаем», шлём одну медиаклавишу.
            KillTimer(g_hwnd, kPendingTimer);
            g_pending = false;
            g_trackSwitched[dir] = true;
            PostAction(dir == kDirUp ? ACT_NEXT_TRACK : ACT_PREV_TRACK);
            return;
        }
        // Второе нажатие пришло после окна, но таймер ещё не успел сработать:
        // первое нажатие отправляем как громкость, второе начинает новое ожидание.
        KillTimer(g_hwnd, kPendingTimer);
        PostAction(VolumeAction(g_pendingDir));
        StartPending(dir, now);
        return;
    }

    if (g_pending) {
        // Другая кнопка: первое нажатие сразу становится шагом громкости.
        KillTimer(g_hwnd, kPendingTimer);
        PostAction(VolumeAction(g_pendingDir));
    }
    StartPending(dir, now);
}

void OnVolumeKeyUp(int dir) {
    g_keyDown[dir] = false;
    g_trackSwitched[dir] = false;
}

LRESULT CALLBACK LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION) {
        const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
        int dir = -1;
        if (kb->vkCode == VK_VOLUME_DOWN) dir = kDirDown;
        else if (kb->vkCode == VK_VOLUME_UP) dir = kDirUp;

        if (dir >= 0) {
            if ((kb->flags & LLKHF_INJECTED) && kb->dwExtraInfo == kInjectTag) {
                // Наша собственная клавиша громкости — пусть Windows меняет громкость.
                return CallNextHookEx(nullptr, nCode, wParam, lParam);
            }
            if (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN) {
                OnVolumeKeyDown(dir, GetTickCount64());
                return 1;
            }
            if (wParam == WM_KEYUP || wParam == WM_SYSKEYUP) {
                OnVolumeKeyUp(dir);
                return 1;
            }
        }
    }
    return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

// ---------------------------------------------------------------------------
// Обход блокировки «громкость ↑» на 100% (Core Audio).
// Раз в 100 мс перебираем активные устройства воспроизведения и, если в имени
// устройства есть «G435», а громкость выше 0.985, ставим −0.375 дБ.

bool ContainsNoCase(const wchar_t* text, const wchar_t* part) {
    if (!text || !part || !*part) return false;
    for (const wchar_t* p = text; *p; ++p) {
        const wchar_t* a = p;
        const wchar_t* b = part;
        while (*a && *b && towlower(*a) == towlower(*b)) {
            ++a;
            ++b;
        }
        if (!*b) return true;
    }
    return false;
}

void ClampG435(IMMDeviceEnumerator* enumerator) {
    IMMDeviceCollection* collection = nullptr;
    if (FAILED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &collection)) ||
        !collection) {
        return;
    }

    UINT total = 0;
    collection->GetCount(&total);
    for (UINT i = 0; i < total; ++i) {
        IMMDevice* device = nullptr;
        if (FAILED(collection->Item(i, &device)) || !device) continue;

        bool isG435 = false;
        IPropertyStore* store = nullptr;
        if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &store)) && store) {
            PROPVARIANT name;
            PropVariantInit(&name);
            if (SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &name)) &&
                name.vt == VT_LPWSTR) {
                isG435 = ContainsNoCase(name.pwszVal, L"G435");
            }
            PropVariantClear(&name);
            store->Release();
        }

        if (isG435) {
            IAudioEndpointVolume* volume = nullptr;
            if (SUCCEEDED(device->Activate(IID_IAudioEndpointVolume, CLSCTX_ALL, nullptr,
                                           reinterpret_cast<void**>(&volume))) &&
                volume) {
                float level = 0.0f;
                if (SUCCEEDED(volume->GetMasterVolumeLevelScalar(&level)) &&
                    level > kGuardThreshold) {
                    volume->SetMasterVolumeLevel(kGuardLevelDb, nullptr);
                }
                volume->Release();
            }
        }
        device->Release();
    }
    collection->Release();
}

DWORD WINAPI VolumeGuardProc(LPVOID) {
    const HRESULT coInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IMMDeviceEnumerator* enumerator = nullptr;
    CoCreateInstance(CLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL, IID_IMMDeviceEnumerator,
                     reinterpret_cast<void**>(&enumerator));

    for (;;) {
        if (enumerator) ClampG435(enumerator);
        if (g_guardReady) SetEvent(g_guardReady);
        if (WaitForSingleObject(g_guardQuit, kGuardPollMs) != WAIT_TIMEOUT) break;
    }

    if (enumerator) enumerator->Release();
    if (SUCCEEDED(coInit)) CoUninitialize();
    return 0;
}

void StopVolumeGuard();

bool StartVolumeGuard() {
    g_guardQuit = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_guardReady = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_guardQuit || !g_guardReady) {
        StopVolumeGuard();
        return false;
    }
    g_guardThread = CreateThread(nullptr, 0, VolumeGuardProc, nullptr, 0, nullptr);
    if (!g_guardThread) {
        StopVolumeGuard();
        return false;
    }
    // Ждём первый проход, чтобы хук не начал работу, пока G435 ещё на 100%.
    WaitForSingleObject(g_guardReady, 1500);
    g_guardActive = true;
    return true;
}

void StopVolumeGuard() {
    g_guardActive = false;
    if (g_guardThread) {
        if (g_guardQuit) SetEvent(g_guardQuit);
        if (WaitForSingleObject(g_guardThread, 3000) == WAIT_OBJECT_0) {
            CloseHandle(g_guardThread);
        }
        g_guardThread = nullptr;
    }
    if (g_guardQuit) {
        CloseHandle(g_guardQuit);
        g_guardQuit = nullptr;
    }
    if (g_guardReady) {
        CloseHandle(g_guardReady);
        g_guardReady = nullptr;
    }
}

// ---------------------------------------------------------------------------
// Автозапуск (HKCU\...\Run)

bool GetQuotedExePath(wchar_t* out, size_t outCount) {
    wchar_t path[2048];
    const DWORD n = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(ARRAYSIZE(path)));
    if (n == 0 || n >= ARRAYSIZE(path)) return false;
    const size_t len = wcslen(path);
    if (len + 3 > outCount) return false;
    out[0] = L'"';
    wmemcpy(out + 1, path, len);
    out[len + 1] = L'"';
    out[len + 2] = L'\0';
    return true;
}

bool IsAutostartEnabled() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS)
        return false;

    DWORD type = 0;
    const LONG r = RegQueryValueExW(key, kRunValue, nullptr, &type, nullptr, nullptr);
    RegCloseKey(key);
    return r == ERROR_SUCCESS && type == REG_SZ;
}

bool SetAutostart(bool on) {
    if (!on) {
        HKEY key = nullptr;
        const LONG open = RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_SET_VALUE, &key);
        if (open == ERROR_FILE_NOT_FOUND) return true;
        if (open != ERROR_SUCCESS) return false;
        const LONG r = RegDeleteValueW(key, kRunValue);
        RegCloseKey(key);
        return r == ERROR_SUCCESS || r == ERROR_FILE_NOT_FOUND;
    }

    wchar_t quoted[2048];
    if (!GetQuotedExePath(quoted, ARRAYSIZE(quoted))) return false;

    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key,
                        nullptr) != ERROR_SUCCESS)
        return false;
    const LONG r = RegSetValueExW(
        key, kRunValue, 0, REG_SZ, reinterpret_cast<const BYTE*>(quoted),
        static_cast<DWORD>((wcslen(quoted) + 1) * sizeof(wchar_t)));
    RegCloseKey(key);
    return r == ERROR_SUCCESS;
}

// ---------------------------------------------------------------------------
// Трей и скрытое окно

void ShowAbout(HWND owner) {
    wchar_t text[2048];
    wsprintfW(text, kAboutFormat, static_cast<unsigned>(g_windowMs));
    lstrcatW(text, g_guardActive ? kAboutGuardOn
                                 : (g_guardEnabled ? kAboutGuardFailed : kAboutGuardOff));
    MessageBoxW(owner, text, kAppTitle, MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
}

bool AddTrayIcon(HWND hwnd) {
    NOTIFYICONDATAW nid = {};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd;
    nid.uID = 1;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = kTrayMsg;
    nid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    lstrcpynW(nid.szTip, kTrayTip, ARRAYSIZE(nid.szTip));

    // Проводник может быть ещё не готов сразу после входа в Windows.
    for (int attempt = 0; attempt < 10; ++attempt) {
        if (Shell_NotifyIconW(NIM_ADD, &nid)) {
            g_trayAdded = true;
            return true;
        }
        Sleep(150);
    }
    return false;
}

void RemoveTrayIcon(HWND hwnd) {
    if (!g_trayAdded) return;
    NOTIFYICONDATAW nid = {};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd;
    nid.uID = 1;
    Shell_NotifyIconW(NIM_DELETE, &nid);
    g_trayAdded = false;
}

void HandleMenuCommand(HWND hwnd, UINT cmd) {
    if (cmd == IDM_AUTOSTART) {
        if (!SetAutostart(!IsAutostartEnabled())) {
            MessageBoxW(hwnd, L"Не удалось изменить автозапуск в реестре пользователя.",
                        kAppTitle, MB_OK | MB_ICONWARNING | MB_SETFOREGROUND);
        }
    } else if (cmd == IDM_ABOUT) {
        ShowAbout(hwnd);
    } else if (cmd == IDM_EXIT) {
        DestroyWindow(hwnd);
    }
}

void ShowTrayMenu(HWND hwnd) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    AppendMenuW(menu, MF_STRING | (IsAutostartEnabled() ? MF_CHECKED : MF_UNCHECKED),
                IDM_AUTOSTART, L"&Запускать при входе в Windows");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_ABOUT, L"&О программе…");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_EXIT, L"В&ыход");

    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    const int cmd = TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY, pt.x,
                                   pt.y, 0, hwnd, nullptr);
    DestroyMenu(menu);
    PostMessageW(hwnd, WM_NULL, 0, 0);

    if (cmd != 0) HandleMenuCommand(hwnd, static_cast<UINT>(cmd));
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (g_taskbarCreatedMsg != 0 && msg == g_taskbarCreatedMsg) {
        // Проводник перезапустился — возвращаем значок в трей.
        g_trayAdded = false;
        AddTrayIcon(hwnd);
        return 0;
    }

    switch (msg) {
    case kTrayMsg:
        if (lParam == WM_RBUTTONUP || lParam == WM_CONTEXTMENU) {
            ShowTrayMenu(hwnd);
        } else if (lParam == WM_LBUTTONDBLCLK) {
            ShowAbout(hwnd);
        }
        return 0;

    case kSendMsg:
        SendAction(static_cast<Action>(wParam));
        return 0;

    case WM_TIMER:
        if (wParam == kPendingTimer) {
            KillTimer(hwnd, kPendingTimer);
            if (g_pending) {
                // Второго нажатия так и не было — это была обычная громкость.
                g_pending = false;
                PostAction(VolumeAction(g_pendingDir));
            }
        }
        return 0;

    case WM_COMMAND:
        HandleMenuCommand(hwnd, LOWORD(wParam));
        return 0;

    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;

    case WM_ENDSESSION:
        if (wParam != 0) DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        RemoveTrayIcon(hwnd);
        if (g_pending) {
            // Не теряем последнее одиночное нажатие при выходе.
            KillTimer(hwnd, kPendingTimer);
            g_pending = false;
            SendAction(VolumeAction(g_pendingDir));
        }
        g_hwnd = nullptr;
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// ---------------------------------------------------------------------------
// Командная строка

enum class ParseResult { Ok, ShowHelp, Error };

ParseResult ParseCommandLine(int& windowMs, bool& guardEnabled) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return ParseResult::Ok;

    ParseResult result = ParseResult::Ok;
    for (int i = 1; i < argc && result == ParseResult::Ok; ++i) {
        if (_wcsicmp(argv[i], L"--help") == 0 || _wcsicmp(argv[i], L"-h") == 0 ||
            _wcsicmp(argv[i], L"/?") == 0) {
            result = ParseResult::ShowHelp;
            break;
        }
        if (_wcsicmp(argv[i], L"--no-guard") == 0) {
            guardEnabled = false;
            continue;
        }

        const wchar_t* value = nullptr;
        if (_wcsicmp(argv[i], L"--window") == 0) {
            if (i + 1 < argc) value = argv[++i];
        } else if (_wcsnicmp(argv[i], L"--window=", 9) == 0) {
            value = argv[i] + 9;
        } else {
            continue;
        }

        if (!value || !*value) {
            result = ParseResult::Error;
            break;
        }
        wchar_t* end = nullptr;
        const long v = wcstol(value, &end, 10);
        if (end == value || *end != L'\0' || v < kMinWindowMs || v > kMaxWindowMs) {
            result = ParseResult::Error;
            break;
        }
        windowMs = static_cast<int>(v);
    }
    LocalFree(argv);
    return result;
}

} // namespace

int WINAPI WinMain(HINSTANCE inst, HINSTANCE, LPSTR, int) {
    g_inst = inst;

    int windowMs = kDefaultWindowMs;
    bool guardEnabled = true;
    const ParseResult parsed = ParseCommandLine(windowMs, guardEnabled);
    if (parsed == ParseResult::ShowHelp) {
        MessageBoxW(nullptr, kHelpText, kAppTitle, MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
        return 0;
    }
    if (parsed == ParseResult::Error) {
        wchar_t text[256];
        wsprintfW(text,
                  L"Неверное значение --window.\nДопустимо от %d до %d мс, например:\n"
                  L"g435_media.exe --window 400",
                  kMinWindowMs, kMaxWindowMs);
        MessageBoxW(nullptr, text, kAppTitle, MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
        return 2;
    }
    g_windowMs = windowMs;
    g_guardEnabled = guardEnabled;

    g_instanceMutex = CreateMutexW(nullptr, TRUE, kMutexName);
    if (!g_instanceMutex) {
        MessageBoxW(nullptr, L"Не удалось создать объект синхронизации.", kAppTitle,
                    MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
        return 1;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        MessageBoxW(nullptr,
                    L"G435 Media Keys уже запущена.\n"
                    L"Её значок находится в области уведомлений (трее).",
                    kAppTitle, MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
        CloseHandle(g_instanceMutex);
        return 0;
    }

    g_taskbarCreatedMsg = RegisterWindowMessageW(L"TaskbarCreated");

    WNDCLASSW wc = {};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.lpszClassName = kWndClass;
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    if (!RegisterClassW(&wc)) {
        MessageBoxW(nullptr, L"Не удалось зарегистрировать класс окна.", kAppTitle,
                    MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
        CloseHandle(g_instanceMutex);
        return 1;
    }

    g_hwnd = CreateWindowExW(0, kWndClass, kAppTitle, WS_OVERLAPPEDWINDOW, 0, 0, 0, 0, nullptr,
                             nullptr, inst, nullptr);
    if (!g_hwnd) {
        MessageBoxW(nullptr, L"Не удалось создать скрытое окно.", kAppTitle,
                    MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
        CloseHandle(g_instanceMutex);
        return 1;
    }

    if (!AddTrayIcon(g_hwnd)) {
        MessageBoxW(g_hwnd,
                    L"Не удалось добавить значок в трей.\n"
                    L"Проверьте, что Проводник Windows запущен, и повторите попытку.",
                    kAppTitle, MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
        DestroyWindow(g_hwnd);
        CloseHandle(g_instanceMutex);
        return 1;
    }

    if (g_guardEnabled && !StartVolumeGuard()) {
        MessageBoxW(g_hwnd,
                    L"Не удалось запустить контроль громкости G435.\n"
                    L"На 100% двойное нажатие ↑ переключать трек не будет.",
                    kAppTitle, MB_OK | MB_ICONWARNING | MB_SETFOREGROUND);
    }

    g_hook = SetWindowsHookExW(WH_KEYBOARD_LL, LowLevelKeyboardProc, inst, 0);
    if (!g_hook) {
        wchar_t text[256];
        wsprintfW(text, L"Не удалось установить перехват клавиатуры (код ошибки %lu).",
                  static_cast<unsigned long>(GetLastError()));
        MessageBoxW(g_hwnd, text, kAppTitle, MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
        DestroyWindow(g_hwnd);
        StopVolumeGuard();
        CloseHandle(g_instanceMutex);
        return 1;
    }

    // Небольшое уведомление при запуске, чтобы было понятно, что программа работает.
    {
        NOTIFYICONDATAW nid = {};
        nid.cbSize = sizeof(nid);
        nid.hWnd = g_hwnd;
        nid.uID = 1;
        nid.uFlags = NIF_INFO;
        lstrcpynW(nid.szInfoTitle, kAppTitle, ARRAYSIZE(nid.szInfoTitle));
        const wchar_t* info = nullptr;
        if (g_guardActive) {
            info = L"Запущено. 2× громкость ↑ или ↓ переключают треки.\n"
                   L"Громкость G435 удерживается на шаг ниже 100%, чтобы ↑ не пропадала.";
        } else if (g_guardEnabled) {
            info = L"Запущено. 2× громкость ↑ или ↓ переключают треки.\n"
                   L"Контроль громкости G435 не запустился: на 100% ↑↑ работать не будет.";
        } else {
            info = L"Запущено. 2× громкость ↑ или ↓ переключают треки.\n"
                   L"Обход блокировки ↑ на 100% отключён (--no-guard).";
        }
        lstrcpynW(nid.szInfo, info, ARRAYSIZE(nid.szInfo));
        nid.dwInfoFlags = NIIF_INFO;
        Shell_NotifyIconW(NIM_MODIFY, &nid);
    }

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (g_hook) UnhookWindowsHookEx(g_hook);
    StopVolumeGuard();
    if (g_instanceMutex) CloseHandle(g_instanceMutex);
    return 0;
}
