#ifndef GET_X_LPARAM
#define GET_X_LPARAM(lp) ((int)(short)LOWORD(lp))
#endif
#ifndef GET_Y_LPARAM
#define GET_Y_LPARAM(lp) ((int)(short)HIWORD(lp))
#endif
#pragma comment(linker, "/SUBSYSTEM:WINDOWS")
#include <windows.h>
#include <shellapi.h>
#include <string>
#include <vector>
#include <algorithm>
#include <fstream>
#include <cstdint>
#include <ctime>

HINSTANCE g_hInst;
HWND g_hList;
HWND g_hSearch;
HWND g_hClear;
HWND g_hPreview;
HWND g_hLabelSearch;
HWND g_hLabelPreview;
HFONT g_hFont = NULL;

struct HistoryEntry
{
    std::wstring text;
    std::wstring source; // process name + optional window title
    std::time_t timestamp; // seconds since epoch
};

std::vector<HistoryEntry> g_history;        // stored oldest..newest
std::vector<int> g_displayIndices;          // indices into g_history for displayed items (list order = newest->oldest)

// control IDs
enum ControlIDs
{
    ID_LIST = 1001,
    ID_SEARCH = 1002,
    ID_CLEAR = 1003,
    ID_PREVIEW = 1004,
    // tray menu IDs
    ID_TRAY_SHOW = 2001,
    ID_TRAY_EXIT = 2002,
    // context menu
    ID_CONTEXT_REMOVE = 3001
};

const UINT WM_TRAYICON = WM_APP + 1;
const UINT TRAY_ID = 1;
NOTIFYICONDATAW g_nid = {};

static WNDPROC g_oldListProc = nullptr;
static int g_lastHover = -1;
// NEW: ignore the next clipboard update when we set the clipboard programmatically
static bool g_ignoreNextClipboard = false;
// Helper: get process name from HWND (process filename) and window title
static std::wstring GetSourceFromWindow(HWND hwnd)
{
    if (!hwnd)
        return L"Unknown";

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0)
        return L"Unknown";

    std::wstring procName = L"PID:" + std::to_wstring(pid);
    // Try to open process to query image name
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ, FALSE, pid);
    if (hProc)
    {
        wchar_t path[MAX_PATH] = {};
        DWORD size = MAX_PATH;
        if (QueryFullProcessImageNameW(hProc, 0, path, &size))
        {
            std::wstring full(path);
            size_t pos = full.find_last_of(L"\\/");
            procName = (pos == std::wstring::npos) ? full : full.substr(pos + 1);
        }
        CloseHandle(hProc);
    }

    // Get window title if present
    wchar_t title[512] = {};
    int len = GetWindowTextW(hwnd, title, (int)std::size(title));
    std::wstring titleStr;
    if (len > 0)
        titleStr = title;

    if (!titleStr.empty())
        return procName + L" - " + titleStr;

    return procName;
}

static std::wstring GetHistoryFilePath()
{
    wchar_t buf[MAX_PATH] = {};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, (DWORD)std::size(buf));
    if (n == 0 || n >= std::size(buf))
        return L"history.bin";
    std::wstring folder = std::wstring(buf) + L"\\ClipboardHistoryApp";
    CreateDirectoryW(folder.c_str(), NULL);
    return folder + L"\\history.bin";
}

static void SaveHistory()
{
    std::wstring path = GetHistoryFilePath();
    std::ofstream ofs(path, std::ios::binary);
    if (!ofs)
        return;
    uint32_t count = (uint32_t)g_history.size();
    ofs.write(reinterpret_cast<const char*>(&count), sizeof(count));
    for (const auto& e : g_history)
    {
        int64_t ts = (int64_t)e.timestamp;
        ofs.write(reinterpret_cast<const char*>(&ts), sizeof(ts));

        uint32_t srcLen = (uint32_t)e.source.size();
        ofs.write(reinterpret_cast<const char*>(&srcLen), sizeof(srcLen));
        if (srcLen)
            ofs.write(reinterpret_cast<const char*>(e.source.data()), srcLen * sizeof(wchar_t));

        uint32_t textLen = (uint32_t)e.text.size();
        ofs.write(reinterpret_cast<const char*>(&textLen), sizeof(textLen));
        if (textLen)
            ofs.write(reinterpret_cast<const char*>(e.text.data()), textLen * sizeof(wchar_t));
    }
}

static void LoadHistory()
{
    std::wstring path = GetHistoryFilePath();
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs)
        return;
    uint32_t count = 0;
    ifs.read(reinterpret_cast<char*>(&count), sizeof(count));
    for (uint32_t i = 0; i < count; ++i)
    {
        int64_t ts = 0;
        ifs.read(reinterpret_cast<char*>(&ts), sizeof(ts));

        uint32_t srcLen = 0;
        ifs.read(reinterpret_cast<char*>(&srcLen), sizeof(srcLen));
        std::wstring src;
        if (srcLen)
        {
            src.resize(srcLen);
            ifs.read(reinterpret_cast<char*>(&src[0]), srcLen * sizeof(wchar_t));
        }

        uint32_t textLen = 0;
        ifs.read(reinterpret_cast<char*>(&textLen), sizeof(textLen));
        std::wstring txt;
        if (textLen)
        {
            txt.resize(textLen);
            ifs.read(reinterpret_cast<char*>(&txt[0]), textLen * sizeof(wchar_t));
        }

        HistoryEntry e;
        e.timestamp = (std::time_t)ts;
        e.source = std::move(src);
        e.text = std::move(txt);
        g_history.push_back(std::move(e));
    }
}

static std::wstring FormatTimestamp(std::time_t t)
{
    if (t == 0) return L"";
    std::tm tm{};
    localtime_s(&tm, &t);

    wchar_t dateBuf[64] = {};
    wchar_t timeBuf[64] = {};

    // date: YYYY-MM-DD
    wcsftime(dateBuf, _countof(dateBuf), L"%Y-%m-%d", &tm);
    // time: 12-hour with AM/PM, minutes only (no seconds)
    wcsftime(timeBuf, _countof(timeBuf), L"%I:%M %p", &tm);

    std::wstring dateStr(dateBuf);
    std::wstring timeStr(timeBuf);

    // remove leading zero from hour (e.g. "03:00 AM" -> "3:00 AM")
    if (!timeStr.empty() && timeStr[0] == L'0')
        timeStr.erase(0, 1);

    return dateStr + L" " + timeStr;
}

void UpdateList(const std::wstring& filter = L"")
{
    SendMessageW(g_hList, LB_RESETCONTENT, 0, 0);
    g_displayIndices.clear();

    // iterate g_history newest->oldest
    for (int i = (int)g_history.size() - 1; i >= 0; --i)
    {
        if (filter.empty() || g_history[i].text.find(filter) != std::wstring::npos || g_history[i].source.find(filter) != std::wstring::npos)
        {
            // show a short preview text in the list (first line)
            std::wstring oneLine = g_history[i].text;
            size_t pos = oneLine.find(L'\n');
            if (pos != std::wstring::npos)
                oneLine.resize(pos);
            SendMessageW(g_hList, LB_ADDSTRING, 0, (LPARAM)oneLine.c_str());
            g_displayIndices.push_back(i);
        }
    }

    // clear preview when nothing selected
    SetWindowTextW(g_hPreview, L"");
}

// Subclassed list proc to detect hover over items
LRESULT CALLBACK ListSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg)
    {
    case WM_MOUSEMOVE:
    {
        int x = GET_X_LPARAM(lParam);
        int y = GET_Y_LPARAM(lParam);
        LRESULT r = SendMessageW(hwnd, LB_ITEMFROMPOINT, 0, MAKELPARAM(x, y));
        int idx = (int)LOWORD(r);
        bool onItem = (HIWORD(r) == 0);
        if (!onItem) idx = -1;
        if (idx != g_lastHover)
        {
            g_lastHover = idx;
            // notify parent to update hover preview; send index (-1 means none)
            PostMessageW(GetParent(hwnd), WM_USER + 101, (WPARAM)idx, 0);
        }
        // start tracking mouse leave
        TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, hwnd, 0 };
        TrackMouseEvent(&tme);
        break;
    }
    case WM_MOUSELEAVE:
        if (g_lastHover != -1)
        {
            g_lastHover = -1;
            PostMessageW(GetParent(hwnd), WM_USER + 101, (WPARAM)-1, 0);
        }
        break;
    }
    return CallWindowProcW(g_oldListProc, hwnd, msg, wParam, lParam);
}

void ShowTrayMenu(HWND hwnd)
{
    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);

    HMENU hMenu = CreatePopupMenu();
    if (hMenu)
    {
        AppendMenuW(hMenu, MF_STRING, ID_TRAY_SHOW, L"Show");
        AppendMenuW(hMenu, MF_STRING, ID_TRAY_EXIT, L"Exit");

        TrackPopupMenu(hMenu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, hwnd, NULL);
        DestroyMenu(hMenu);
        PostMessage(hwnd, WM_NULL, 0, 0);
    }
}

// Helper to create a clean UI font (Segoe UI if available)
static HFONT CreateUiFont(int pts = 9)
{
    // Use a reasonable default Segoe UI size; fallback will be automatic if not present
    return CreateFontW(
        -MulDiv(pts, GetDeviceCaps(GetDC(NULL), LOGPIXELSY), 72), // height
        0, 0, 0,
        FW_NORMAL,
        FALSE, FALSE, FALSE,
        DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        VARIABLE_PITCH, L"Segoe UI");
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg)
    {
    case WM_CREATE:
    {
        // Create a clean UI font once and apply to controls
        g_hFont = CreateUiFont(10);

        // Load persisted history
        LoadHistory();

        // Calculate initial layout using client rect so resizing will be clean later
        RECT rcClient;
        GetClientRect(hwnd, &rcClient);
        int margin = 12;
        int spacing = 8;
        int previewW = 220;
        int clientW = rcClient.right - rcClient.left;
        int clientH = rcClient.bottom - rcClient.top;
        int listW = max(160, clientW - previewW - margin * 3);
        int searchH = 26;
        int buttonW = 90;

        // Labels
        g_hLabelSearch = CreateWindowW(L"STATIC", L"Search", WS_CHILD | WS_VISIBLE,
            margin, margin - 2, listW, 16, hwnd, NULL, g_hInst, nullptr);

        g_hLabelPreview = CreateWindowW(L"STATIC", L"Preview", WS_CHILD | WS_VISIBLE,
            margin + listW + spacing, margin - 2, previewW, 16, hwnd, NULL, g_hInst, nullptr);

        // Search edit (single line) - placed under Search label
        g_hSearch = CreateWindowW(L"EDIT", nullptr,
            WS_CHILD | WS_VISIBLE | WS_BORDER | ES_LEFT | ES_AUTOHSCROLL,
            margin, margin + 14, listW - buttonW - spacing, searchH, hwnd, (HMENU)ID_SEARCH, g_hInst, nullptr);

        // Clear button (to right of search box)
        g_hClear = CreateWindowW(L"BUTTON", L"Clear",
            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            margin + listW - buttonW, margin + 14, buttonW, searchH, hwnd, (HMENU)ID_CLEAR, g_hInst, nullptr);

        // List box (left)
        g_hList = CreateWindowW(L"LISTBOX", nullptr,
            WS_CHILD | WS_VISIBLE | WS_BORDER | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT,
            margin, margin + 14 + searchH + spacing, listW, clientH - (margin + 14 + searchH + spacing) - margin, hwnd, (HMENU)ID_LIST, g_hInst, nullptr);

        // Preview (right) - multiline read-only edit with client edge
        g_hPreview = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", nullptr,
            WS_CHILD | WS_VISIBLE | WS_BORDER | ES_LEFT | ES_READONLY | ES_MULTILINE | ES_AUTOVSCROLL | ES_AUTOHSCROLL,
            margin + listW + spacing, margin + 14, previewW, clientH - margin - 14, hwnd, (HMENU)ID_PREVIEW, g_hInst, nullptr);

        // Apply font to controls and labels
        if (g_hFont)
        {
            SendMessageW(g_hLabelSearch, WM_SETFONT, (WPARAM)g_hFont, TRUE);
            SendMessageW(g_hLabelPreview, WM_SETFONT, (WPARAM)g_hFont, TRUE);
            SendMessageW(g_hSearch, WM_SETFONT, (WPARAM)g_hFont, TRUE);
            SendMessageW(g_hClear, WM_SETFONT, (WPARAM)g_hFont, TRUE);
            SendMessageW(g_hList, WM_SETFONT, (WPARAM)g_hFont, TRUE);
            SendMessageW(g_hPreview, WM_SETFONT, (WPARAM)g_hFont, TRUE);
        }

        // Make list visually cleaner: disable integral height and set tab stops for readability
        const int tabs = 1;
        int tabStops[tabs] = { 300 };
        SendMessageW(g_hList, LB_SETTABSTOPS, (WPARAM)tabs, (LPARAM)tabStops);

        // subclass list to detect hover
        g_oldListProc = (WNDPROC)SetWindowLongPtrW(g_hList, GWLP_WNDPROC, (LONG_PTR)ListSubclassProc);

        // Add tray icon
        g_nid.cbSize = sizeof(g_nid);
        g_nid.hWnd = hwnd;
        g_nid.uID = TRAY_ID;
        g_nid.uCallbackMessage = WM_TRAYICON;
        g_nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        g_nid.hIcon = LoadIcon(NULL, IDI_APPLICATION);
        wcscpy_s(g_nid.szTip, L"Clipboard History");
        Shell_NotifyIconW(NIM_ADD, &g_nid);

        AddClipboardFormatListener(hwnd);

        // populate list from loaded history
        UpdateList();

        break;
    }

    case WM_CONTEXTMENU:
    {
        HWND hCtrl = (HWND)wParam;
        if (hCtrl == g_hList)
        {
            POINT ptScreen;
            // lParam may be -1 when invoked via keyboard; handle that.
            if ((int)LOWORD(lParam) == -1 && (int)HIWORD(lParam) == -1)
            {
                GetCursorPos(&ptScreen);
            }
            else
            {
                ptScreen.x = (int)(short)LOWORD(lParam);
                ptScreen.y = (int)(short)HIWORD(lParam);
            }

            // Convert to list client coords
            POINT ptClient = ptScreen;
            ScreenToClient(g_hList, &ptClient);

            LRESULT r = SendMessageW(g_hList, LB_ITEMFROMPOINT, 0, MAKELPARAM(ptClient.x, ptClient.y));
            int idx = (int)LOWORD(r);
            bool onItem = (HIWORD(r) == 0);

            if (onItem && idx >= 0 && idx < (int)g_displayIndices.size())
            {
                HMENU hMenu = CreatePopupMenu();
                if (hMenu)
                {
                    AppendMenuW(hMenu, MF_STRING, ID_CONTEXT_REMOVE, L"Remove");
                    // Show at screen point, return selected command
                    int cmd = TrackPopupMenu(hMenu, TPM_RIGHTBUTTON | TPM_RETURNCMD, ptScreen.x, ptScreen.y, 0, hwnd, NULL);
                    DestroyMenu(hMenu);
                    if (cmd == ID_CONTEXT_REMOVE)
                    {
                        int histIndex = g_displayIndices[idx];
                        if (histIndex >= 0 && histIndex < (int)g_history.size())
                        {
                            g_history.erase(g_history.begin() + histIndex);
                            SaveHistory();

                            // reapply current filter
                            int len = (int)GetWindowTextLengthW(g_hSearch);
                            std::wstring filter;
                            filter.resize(len);
                            GetWindowTextW(g_hSearch, &filter[0], len + 1);
                            UpdateList(filter);
                        }
                    }
                }
            }
            else
            {
                // clicked empty area -> clear selection & preview
                SendMessageW(g_hList, LB_SETCURSEL, (WPARAM)-1, 0);
                SetWindowTextW(g_hPreview, L"");
            }
            return 0;
        }
        break;
    }

    case WM_TRAYICON:
        switch (LOWORD(lParam))
        {
        case WM_RBUTTONUP:
            ShowTrayMenu(hwnd);
            break;
        case WM_LBUTTONDBLCLK:
        case WM_LBUTTONUP:
            ShowWindow(hwnd, SW_SHOW);
            SetForegroundWindow(hwnd);
            break;
        }
        break;

    case WM_CLIPBOARDUPDATE:
    {
        // If we just set the clipboard from inside the app (double-click copy),
        // ignore this one-time notification so it doesn't re-add into history.
        if (g_ignoreNextClipboard)
        {
            g_ignoreNextClipboard = false;
            break;
        }

        if (IsClipboardFormatAvailable(CF_UNICODETEXT))
        {
            HWND owner = GetClipboardOwner();

            if (OpenClipboard(hwnd))
            {
                HANDLE hData = GetClipboardData(CF_UNICODETEXT);
                if (hData)
                {
                    wchar_t* text = (wchar_t*)GlobalLock(hData);
                    if (text)
                    {
                        std::wstring s(text);
                        GlobalUnlock(hData);

                        // Append unbounded history (no MAX_HISTORY) only if different from last
                        if (g_history.empty() || g_history.back().text != s)
                        {
                            HistoryEntry e;
                            e.text = s;
                            e.source = GetSourceFromWindow(owner);
                            e.timestamp = std::time(nullptr);
                            g_history.push_back(e);

                            // persist immediately
                            SaveHistory();

                            // apply current filter
                            int len = (int)GetWindowTextLengthW(g_hSearch);
                            std::wstring filter;
                            filter.resize(len);
                            GetWindowTextW(g_hSearch, &filter[0], len + 1);
                            UpdateList(filter);
                        }
                    }
                }
                CloseClipboard();
            }
        }
        break;
    }

    case WM_USER + 101: // hover update from subclass (wParam = index or -1)
    {
        int hoverIndex = (int)wParam;
        // if user has an item selected, keep showing selection text; otherwise show hover preview
        int sel = (int)SendMessageW(g_hList, LB_GETCURSEL, 0, 0);
        if (sel >= 0 && sel < (int)g_displayIndices.size())
        {
            // selection preview (show just text)
            const std::wstring& s = g_history[g_displayIndices[sel]].text;
            SetWindowTextW(g_hPreview, s.c_str());
        }
        else if (hoverIndex >= 0 && hoverIndex < (int)g_displayIndices.size())
        {
            const HistoryEntry& he = g_history[g_displayIndices[hoverIndex]];
            std::wstring combined = L"From: " + he.source + L"\r\nTime: " + FormatTimestamp(he.timestamp) + L"\r\n\r\n" + he.text;
            SetWindowTextW(g_hPreview, combined.c_str());
        }
        else
        {
            SetWindowTextW(g_hPreview, L"");
        }
        break;
    }

    case WM_COMMAND:
    {
        int id = LOWORD(wParam);
        int notify = HIWORD(wParam);

        if (id == ID_LIST)
        {
            if (notify == LBN_DBLCLK)
            {
                int index = (int)SendMessageW(g_hList, LB_GETCURSEL, 0, 0);
                if (index >= 0 && index < (int)g_displayIndices.size())
                {
                    const std::wstring& s = g_history[g_displayIndices[index]].text;

                    // Mark that we are about to set the clipboard so the resulting
                    // WM_CLIPBOARDUPDATE will be ignored once.
                    g_ignoreNextClipboard = true;

                    if (OpenClipboard(hwnd))
                    {
                        EmptyClipboard();
                        SIZE_T bytes = (s.size() + 1) * sizeof(wchar_t);
                        HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
                        if (hMem)
                        {
                            wchar_t* dest = (wchar_t*)GlobalLock(hMem);
                            if (dest)
                            {
                                memcpy(dest, s.c_str(), bytes);
                                GlobalUnlock(hMem);
                                SetClipboardData(CF_UNICODETEXT, hMem);
                            }
                            else
                            {
                                GlobalFree(hMem);
                            }
                        }
                        CloseClipboard();
                    }
                }
            }
            else if (notify == LBN_SELCHANGE)
            {
                int index = (int)SendMessageW(g_hList, LB_GETCURSEL, 0, 0);
                if (index >= 0 && index < (int)g_displayIndices.size())
                {
                    const std::wstring& s = g_history[g_displayIndices[index]].text;
                    SetWindowTextW(g_hPreview, s.c_str());
                }
            }
        }
        else if (id == ID_SEARCH && notify == EN_CHANGE)
        {
            int len = (int)GetWindowTextLengthW(g_hSearch);
            std::wstring filter;
            filter.resize(len);
            GetWindowTextW(g_hSearch, &filter[0], len + 1);

            UpdateList(filter);
        }
        else if (id == ID_CLEAR && notify == BN_CLICKED)
        {
            g_history.clear();
            SaveHistory();
            UpdateList();
        }
        else if (id == ID_TRAY_SHOW)
        {
            ShowWindow(hwnd, SW_SHOW);
            SetForegroundWindow(hwnd);
        }
        else if (id == ID_TRAY_EXIT)
        {
            DestroyWindow(hwnd);
        }
        break;
    }

    case WM_SIZE:
    {
        RECT rc;
        GetClientRect(hwnd, &rc);
        int margin = 12;
        int spacing = 8;
        int previewW = 220;
        int clientW = rc.right - rc.left;
        int clientH = rc.bottom - rc.top;
        int listW = max(160, clientW - previewW - margin * 3);
        int searchH = 26;
        int buttonW = 90;

        // reposition labels
        MoveWindow(g_hLabelSearch, margin, margin - 2, listW, 16, TRUE);
        MoveWindow(g_hLabelPreview, margin + listW + spacing, margin - 2, previewW, 16, TRUE);

        // search & clear
        MoveWindow(g_hSearch, margin, margin + 14, listW - buttonW - spacing, searchH, TRUE);
        MoveWindow(g_hClear, margin + listW - buttonW, margin + 14, buttonW, searchH, TRUE);

        // list & preview
        MoveWindow(g_hList, margin, margin + 14 + searchH + spacing, listW, clientH - (margin + 14 + searchH + spacing) - margin, TRUE);
        MoveWindow(g_hPreview, margin + listW + spacing, margin + 14, previewW, clientH - margin - 14, TRUE);
        break;
    }

    case WM_CLOSE:
        ShowWindow(hwnd, SW_HIDE);
        return 0;

    case WM_DESTROY:
        RemoveClipboardFormatListener(hwnd);
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        if (g_nid.hIcon)
        {
            DestroyIcon(g_nid.hIcon);
            g_nid.hIcon = NULL;
        }
        if (g_hFont)
        {
            DeleteObject(g_hFont);
            g_hFont = NULL;
        }
        // persist history on exit
        SaveHistory();
        PostQuitMessage(0);
        break;

    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    return 0;
}

int APIENTRY wWinMain(HINSTANCE hInstance, HINSTANCE, LPWSTR, int)
{
    g_hInst = hInstance;

    const wchar_t CLASS_NAME[] = L"ClipboardHistoryWindow";

    WNDCLASSW wc = {};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = CLASS_NAME;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);

    RegisterClassW(&wc);

    HWND hwnd = CreateWindowExW(
        0, CLASS_NAME, L"Clipboard History",
        WS_OVERLAPPEDWINDOW & ~WS_MAXIMIZEBOX,
        CW_USEDEFAULT, CW_USEDEFAULT, 640, 420,
        nullptr, nullptr, hInstance, nullptr
    );

    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0))
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}