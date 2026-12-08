// MainFrm.cpp : implmentation of the CMainFrame class
//
/////////////////////////////////////////////////////////////////////////////

#include "stdafx.h"
#include "resource.h"

#include <string>
#include <sstream>
#include "Aboutdlg.h"
#include "MainFrm.h"
#include "PlayList.h"
#include "CFileOpenDialog.h"
#include "PropertiesDlg.h"
#include "PropSheet.h"
#include "ScrnFrm.h"

#include "Audio.h"
#include "Psid.h"
#include "TedPlay.h"
#include "SIDSoundLib.h"

#include "registry.h"
#ifdef _DEBUG
#include <assert.h>
#endif

#define APPNAME _T("WinTedPlay")
#define UPDATE_FREQ_MS 10
// Persistent waveform backbuffer. All access is from the UI thread.
// IDC_WAVEOUT is an SS_OWNERDRAW static control, so its drawing is handled
// through WM_DRAWITEM sent to the parent dialog.
static HWND g_wavePlotterHwnd = NULL;
static WNDPROC g_wavePlotterParentOldProc = NULL;
static HDC g_wavePlotterMemDC = NULL;
static HBITMAP g_wavePlotterBitmap = NULL;
static HBITMAP g_wavePlotterDefaultBitmap = NULL;
static int g_wavePlotterWidth = 0;
static int g_wavePlotterHeight = 0;
static bool g_wavePlotterHasFrame = false;
static bool g_wavePlotterWasPlaying = false;

static void DestroyWavePlotterBackBuffer()
{
	if (g_wavePlotterMemDC) {
		if (g_wavePlotterDefaultBitmap)
			::SelectObject(g_wavePlotterMemDC, g_wavePlotterDefaultBitmap);
		if (g_wavePlotterBitmap)
			::DeleteObject(g_wavePlotterBitmap);
		::DeleteDC(g_wavePlotterMemDC);
	}

	g_wavePlotterMemDC = NULL;
	g_wavePlotterBitmap = NULL;
	g_wavePlotterDefaultBitmap = NULL;
	g_wavePlotterWidth = 0;
	g_wavePlotterHeight = 0;
	g_wavePlotterHasFrame = false;
	g_wavePlotterWasPlaying = false;
}

static bool EnsureWavePlotterBackBuffer(HWND hwnd, int width, int height)
{
	if (width <= 0 || height <= 0)
		return false;

	if (g_wavePlotterMemDC && g_wavePlotterWidth == width &&
		g_wavePlotterHeight == height && g_wavePlotterBitmap)
		return true;

	HDC windowDC = ::GetDC(hwnd);
	if (!windowDC)
		return false;

	if (!g_wavePlotterMemDC) {
		g_wavePlotterMemDC = ::CreateCompatibleDC(windowDC);
		if (g_wavePlotterMemDC)
			g_wavePlotterDefaultBitmap =
				(HBITMAP)::GetCurrentObject(g_wavePlotterMemDC, OBJ_BITMAP);
	}

	HBITMAP newBitmap = g_wavePlotterMemDC ?
		::CreateCompatibleBitmap(windowDC, width, height) : NULL;

	if (!newBitmap) {
		::ReleaseDC(hwnd, windowDC);
		return false;
	}

	if (g_wavePlotterMemDC) {
		if (g_wavePlotterBitmap) {
			::SelectObject(g_wavePlotterMemDC, g_wavePlotterDefaultBitmap);
			::DeleteObject(g_wavePlotterBitmap);
		}
		::SelectObject(g_wavePlotterMemDC, newBitmap);
		g_wavePlotterBitmap = newBitmap;
		g_wavePlotterWidth = width;
		g_wavePlotterHeight = height;
		g_wavePlotterHasFrame = false;
	}

	RECT rc = { 0, 0, width, height };
	::FillRect(g_wavePlotterMemDC, &rc, (HBRUSH)::GetStockObject(DKGRAY_BRUSH));

	::ReleaseDC(hwnd, windowDC);
	return true;
}

// Replace the last waveform with a quiet idle trace when playback stops.
// Keep a subtle centre line so the plotter still looks intentional.
static void ClearWavePlotterBackBuffer()
{
	if (!g_wavePlotterMemDC || !g_wavePlotterBitmap ||
		g_wavePlotterWidth <= 0 || g_wavePlotterHeight <= 0)
		return;

	RECT rc = { 0, 0, g_wavePlotterWidth, g_wavePlotterHeight };
	::FillRect(g_wavePlotterMemDC, &rc,
		(HBRUSH)::GetStockObject(DKGRAY_BRUSH));

	HPEN oldPen = (HPEN)::SelectObject(g_wavePlotterMemDC,
		::GetStockObject(DC_PEN));
	::SetDCPenColor(g_wavePlotterMemDC, ::GetSysColor(COLOR_GRAYTEXT));
	const int centerY = g_wavePlotterHeight / 2;
	::MoveToEx(g_wavePlotterMemDC, 0, centerY, NULL);
	::LineTo(g_wavePlotterMemDC, g_wavePlotterWidth, centerY);
	::SelectObject(g_wavePlotterMemDC, oldPen);

	g_wavePlotterHasFrame = true;
	if (g_wavePlotterHwnd)
		::InvalidateRect(g_wavePlotterHwnd, NULL, FALSE);
}

static LRESULT CALLBACK WavePlotterParentWndProc(HWND hwnd, UINT message,
	WPARAM wParam, LPARAM lParam)
{
	if (message == WM_DRAWITEM && g_wavePlotterHwnd) {
		LPDRAWITEMSTRUCT dis = (LPDRAWITEMSTRUCT)lParam;
		if (dis && dis->hwndItem == g_wavePlotterHwnd) {
			RECT rc;
			::GetClientRect(g_wavePlotterHwnd, &rc);
			const int width = rc.right - rc.left;
			const int height = rc.bottom - rc.top;
			if (EnsureWavePlotterBackBuffer(g_wavePlotterHwnd, width, height)) {
				if (g_wavePlotterHasFrame && g_wavePlotterMemDC) {
					::BitBlt(dis->hDC, dis->rcItem.left, dis->rcItem.top,
						width, height, g_wavePlotterMemDC, 0, 0, SRCCOPY);
				} else {
					RECT itemRect = dis->rcItem;
					::FillRect(dis->hDC, &itemRect,
						(HBRUSH)::GetStockObject(DKGRAY_BRUSH));
				}
			}
			return TRUE;
		}
	}

	if (message == WM_NCDESTROY) {
		WNDPROC oldProc = g_wavePlotterParentOldProc;
		::SetWindowLongPtr(hwnd, GWLP_WNDPROC, (LONG_PTR)oldProc);
		g_wavePlotterParentOldProc = NULL;
		g_wavePlotterHwnd = NULL;
		DestroyWavePlotterBackBuffer();
		return ::CallWindowProc(oldProc, hwnd, message, wParam, lParam);
	}

	return ::CallWindowProc(g_wavePlotterParentOldProc,
		hwnd, message, wParam, lParam);
}

static void InstallWavePlotter(HWND parentHwnd, HWND plotterHwnd)
{
	if (!parentHwnd || !plotterHwnd || g_wavePlotterParentOldProc)
		return;

	g_wavePlotterHwnd = plotterHwnd;
	g_wavePlotterParentOldProc = (WNDPROC)::SetWindowLongPtr(parentHwnd,
		GWLP_WNDPROC, (LONG_PTR)WavePlotterParentWndProc);

	RECT rc;
	::GetClientRect(plotterHwnd, &rc);
	EnsureWavePlotterBackBuffer(plotterHwnd,
		rc.right - rc.left, rc.bottom - rc.top);
}


//Get EXE directory.
void CMainFrame::MakePathName(LPTSTR lpFileName)
{
   int length;

   length = ::GetModuleFileName( NULL, lpFileName, MAX_PATH);
   while (length > 0) {
		if (lpFileName[length] == TEXT('\\'))
			break;

        lpFileName[length] = TEXT('\0');
        length--;
   }
}

void CMainFrame::getDefaultPlayListPath(_TCHAR *sFullPath)
{
	_TCHAR dir[MAX_PATH];

	MakePathName(dir);
	::PathCombine(sFullPath, dir, _T("default.pls"));
}

LRESULT CMainFrame::OnInitDialog(UINT /*uMsg*/, WPARAM /*wParam*/, LPARAM /*lParam*/, BOOL& /*bHandled*/)
{
    //Bind keys...
    m_haccelerator = AtlLoadAccelerators(IDR_ACCELERATORS);
	//
	SetWindowText(APPNAME);
	::SetProp(m_hWnd, _T("WinTedPlayMain"), (HANDLE)1);
	CenterWindow();
	//
	HINSTANCE inst = _Module.GetResourceInstance();
	// load application icons
	HICON hIcon = (HICON)::LoadImage(inst, MAKEINTRESOURCE(IDI_APPICON), 
		IMAGE_ICON, ::GetSystemMetrics(SM_CXICON), ::GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR);
	SetIcon(hIcon, TRUE);
	HICON hIconSmall = (HICON)::LoadImage(inst, MAKEINTRESOURCE(IDI_APPICON), 
		IMAGE_ICON, ::GetSystemMetrics(SM_CXSMICON), ::GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR);
	SetIcon(hIconSmall, FALSE);
	// load menu
	HMENU hmenu = ::LoadMenu(inst, MAKEINTRESOURCE(IDR_MENU));
	menu.Attach(hmenu);
	SetMenu(menu);

	// set icons
	//HICON hicon = (HICON) ::LoadImage(inst, MAKEINTRESOURCE(IDI_ICON_PLAY), 
	//	IMAGE_ICON, 16, 16, LR_DEFAULTCOLOR | LR_LOADTRANSPARENT);
	//btnTemp.Attach(GetDlgItem(IDC_BUTTON_TEST));
	//btnTemp.SetIcon(hicon);
	if (SIDSoundLib::connect())
		EnableMenuItem(GetMenu(), ID_TOOLS_SID_RESID, MF_ENABLED);

	// Edit controls
	stTitle.Attach(GetDlgItem(IDC_EDIT_MODULE));
	stAuthor.Attach(GetDlgItem(IDC_EDIT_AUTHOR3));
	stCopyright.Attach(GetDlgItem(IDC_EDIT_COPYRIGHT));
	stSubsong.Attach(GetDlgItem(IDC_EDIT_SUBSONG));
	stTime.Attach(GetDlgItem(IDC_EDIT_TIME));
	// Buttons
	btnPrev.Attach(GetDlgItem(IDC_BUTTON_PREV));
	btnNext.Attach(GetDlgItem(IDC_BUTTON_NEXT));
	btnPlay.Attach(GetDlgItem(IDC_BUTTON_PLAY));
	btnPause.Attach(GetDlgItem(IDC_BUTTON_PAUSE));
	btnStop.Attach(GetDlgItem(IDC_BUTTON_STOP));
	// Trackbars/sliders
	trackBars[TB_VOLUME].Attach(GetDlgItem(IDC_SLIDER_VOLUME));
	trackBars[TB_VOLUME].SetRange(0, 10, TRUE);
	trackBars[TB_VOLUME].SetTic(8);
	//trackBars[TB_VOLUME].SetTicFreq(1);
	trackBars[TB_VOLUME].SetPos(8);
	trackBars[TB_SPEED].Attach(GetDlgItem(IDC_SLIDER_SPEED));
	trackBars[TB_SPEED].SetRange(1, 5, TRUE);
	trackBars[TB_SPEED].SetTic(1);
	trackBars[TB_SPEED].SetPos(3);
	DoDataExchange();
	// checkboxes
	cbChannels[0].Attach(GetDlgItem(IDC_CHECK1));
	cbChannels[1].Attach(GetDlgItem(IDC_CHECK2));
	cbChannels[2].Attach(GetDlgItem(IDC_CHECK3));
	cbChannels[0].SetCheck(1);
	cbChannels[1].SetCheck(1);
	cbChannels[2].SetCheck(1);

	// The owner-draw waveform control is rendered from a persistent backbuffer.
	InstallWavePlotter(m_hWnd, GetDlgItem(IDC_WAVEOUT));

	// fire up the playlist
	EnableMenuItem(GetMenu(), IDM_VIEW_PLAYLIST, MF_ENABLED);
	playListViewDialog.Create(m_hWnd); //, rc, 0);
	// I needed this because GetParent wouldn't work...
	playListViewDialog.setParent(m_hWnd);

	// the control buttons
	enableButtons(0);
	// set focus to the volume control so no caret is shown
	trackBars[TB_VOLUME].SetFocus();

	// register object for message filtering and idle updates
	CMessageLoop* pLoop = _Module.GetMessageLoop();
	ATLASSERT(pLoop != NULL);
	pLoop->AddMessageFilter(this);
	pLoop->AddIdleHandler(this);
	//
		
	// Read settings
	unsigned int regVal = 0;
	if (getRegistryValue(_T("ShowPlayList"), regVal) && regVal) {
		playListViewDialog.ShowWindow(SW_NORMAL);
		::CheckMenuItem(GetMenu(), IDM_VIEW_PLAYLIST, MF_CHECKED);
	}
	if (getRegistryValue(_T("ShowWavePlotter"), regVal) && !regVal) {
		::CheckMenuItem(GetMenu(), ID_VIEW_SHOWWAVEPLOTTER, MF_UNCHECKED);
		::ShowWindow(GetDlgItem(IDC_WAVEOUT), SW_HIDE);
	}
	else
		::CheckMenuItem(GetMenu(), ID_VIEW_SHOWWAVEPLOTTER, MF_CHECKED);
	regVal = vAutoSkipInterval = 0;
	if (getRegistryValue(_T("AutoSkipInterval"), regVal) && regVal) {
		vAutoSkipInterval = regVal;
		SetTimer(0, regVal * 1000);
	}

	return 0;
}

LRESULT CMainFrame::OnDestroy(UINT /*uMsg*/, WPARAM /*wParam*/, LPARAM /*lParam*/, BOOL& bHandled)
{
	// finish recording if applicable
	if (::GetMenuState(GetMenu(), IDM_FILE_CREATEWAV, MF_BYCOMMAND) == MF_CHECKED)
		tedPlayCloseWav();
	// save waveforms
	setRegistryValue(_T("TedChannel1WaveForm"), tedPlayGetWaveform(0));
	setRegistryValue(_T("TedChannel2WaveForm"), tedPlayGetWaveform(1));
	setRegistryValue(_T("AutoSkipInterval"), vAutoSkipInterval);
	// stop playing
	tedplayStop();
	// save the playlist
	HANDLE mutex = playListViewDialog.getMutex();
	DWORD dwWaitResult = WaitForSingleObject(mutex, 0);  // no time-out interval INFINITE
	if (dwWaitResult != STATUS_TIMEOUT) {
		_TCHAR plPath[MAX_PATH];
		getDefaultPlayListPath(plPath);
		playListViewDialog.savePlaylist(plPath);
		ReleaseMutex(playListViewDialog.getMutex());
		CloseHandle(playListViewDialog.getMutex());
	}
	// unregister message filtering and idle updates
	CMessageLoop* pLoop = _Module.GetMessageLoop();
	ATLASSERT(pLoop != NULL);
	pLoop->RemoveMessageFilter(this);
	pLoop->RemoveIdleHandler(this);
	// save settings
	LONG regVal = playListViewDialog.IsWindowVisible();
	setRegistryValue(_T("ShowPlayList"), regVal);
	regVal = ::IsWindowVisible(GetDlgItem(IDC_WAVEOUT));
	setRegistryValue(_T("ShowWavePlotter"), regVal);
	regVal = GetMenuState(GetMenu(), ID_TOOLS_SID_YAPE, MF_BYCOMMAND) == MF_CHECKED ? 1 :0 +
		GetMenuState(GetMenu(), ID_TOOLS_SID_RESID, MF_BYCOMMAND) == MF_CHECKED ? 2 : 0;
	setRegistryValue(_T("EnableSid"), regVal);
	regVal = GetMenuState(GetMenu(), ID_SIDMODEL_FORCE6581, MF_BYCOMMAND) == MF_CHECKED ? 1 : 0 +
		GetMenuState(GetMenu(), ID_SIDMODEL_FORCE8580, MF_BYCOMMAND) == MF_CHECKED ? 2 : 0;
	setRegistryValue(_T("SidModel"), regVal);
	//
	bHandled = FALSE;
	DestroyWindow();
	::PostQuitMessage(0);
	return 1;
}

LRESULT CMainFrame::OnMoving(UINT /*uMsg*/, WPARAM wParam, LPARAM lParam, BOOL& bHandled)
{
	LPRECT newRect = (LPRECT) lParam;
	// Move along playlist window
	//if (playListViewDialog.IsWindowVisible()) 
	{
		RECT rc;
		GetWindowRect(&rc);
        // get how much we moved
		int  newXdelta   = newRect->left - rc.left;
        int  newYdelta   = newRect->top - rc.top;
		// now get the playlist window's metrics
		::GetWindowRect(playListViewDialog.m_hWnd, &rc);
		int  width  = rc.right - rc.left;
        int  height = rc.bottom - rc.top;
		// Move along with the main window
		::MoveWindow(playListViewDialog.m_hWnd, 
			rc.left + newXdelta, rc.top + newYdelta, width, height, TRUE);
	}
	return 0;
}

LRESULT CMainFrame::OnTrackBar(UINT uMsg, WPARAM wParam, LPARAM lParam, BOOL& bHandled)
{
	int value;

	bHandled = FALSE;
	for(int i = 0; i < TB_COUNT; i++) {
		if ((HWND) lParam == trackBars[i].m_hWnd) {

			switch ((int)LOWORD(wParam)) {
				case SB_THUMBTRACK:
				case SB_THUMBPOSITION:
					value = (short)HIWORD(wParam);
					bHandled = TRUE;
					break;
				case SB_ENDSCROLL:
				case SB_LINELEFT:
				case SB_LINERIGHT:
				case SB_PAGELEFT:
				case SB_PAGERIGHT:
					value = trackBars[i].GetPos();
					bHandled = TRUE;
					break;
				default:
					break;
			} // end switch
			switch (i) {
				case 0:
					tedPlaySetVolume(value);
					break;
				case 1:
					tedPlaySetSpeed(value);
					break;
				default: ;
			}
			break;
		}
	}
	if (bHandled) {
	} // end if
	return bHandled;
}

LRESULT CMainFrame::OnTimer(UINT /*uMsg*/, WPARAM wParam, LPARAM lParam, BOOL& bHandled)
{
	switch (wParam) {
		case 0:
			if (tedPlayGetState() == 1)
				playListViewDialog.OnBnClickedBtnNextModule(0, 0, 0, bHandled);
			break;
		case 1:
			{
				static unsigned int prevSecs = -1;
				unsigned int secs = tedplayGetSecondsPlayed();
				if (prevSecs != secs) {
					prevSecs = secs;
					unsigned int hour = secs / 3600;
					unsigned int minute = (secs - hour * 60) / 60;
					unsigned int sec = secs - hour * 3600 - minute * 60;
					_TCHAR txt[64];
					_stprintf(txt, _T("%02u:%02u:%02u"), hour, minute, sec);
					stTime.SetWindowText(txt);
				}
				if (::IsWindowVisible(GetDlgItem(IDC_WAVEOUT)))
					updateWaveOutWindow(true);
			}
			break;
	}
	return 0L;
}

LRESULT CMainFrame::OnPaint(UINT /*uMsg*/, WPARAM /*wParam*/, LPARAM /*lParam*/, BOOL& /*bHandled*/)
{
	PAINTSTRUCT ps;
	BeginPaint(&ps);
	EndPaint(&ps);
	return 0L;
}

void CMainFrame::updateWaveOutWindow(bool updatePosition)
{
	HWND uwHwnd = GetDlgItem(IDC_WAVEOUT);
	if (!uwHwnd)
		return;

	RECT rc;
	::GetClientRect(uwHwnd, &rc);
	const int width = rc.right - rc.left;
	const int height = rc.bottom - rc.top;
	if (width <= 0 || height <= 0)
		return;

	if (!EnsureWavePlotterBackBuffer(uwHwnd, width, height))
		return;

	const int playbackState = tedPlayGetState();
	if (playbackState == 1) {
		g_wavePlotterWasPlaying = true;
	} else if (playbackState == 0 && g_wavePlotterWasPlaying) {
		// Playback has stopped: discard the stale waveform exactly once.
		g_wavePlotterWasPlaying = false;
		ClearWavePlotterBackBuffer();
		return;
	}

	// The callback maintains this snapshot continuously. Copying it never
	// pauses or blocks audio playback. A paused player (state 2) keeps the
	// last waveform; a stopped player is cleared above.
	short samples[441 * 5];
	size_t sampleCount = 0;
	if (updatePosition && playbackState == 1)
		sampleCount = tedPlayCopyLastBuffer(samples,
			sizeof(samples) / sizeof(samples[0]));

	// No new samples: keep the last completed frame in the backbuffer.
	if (sampleCount == 0)
		return;

	short minSample = samples[0];
	short maxSample = samples[0];
	for (size_t i = 1; i < sampleCount; ++i) {
		if (samples[i] < minSample) minSample = samples[i];
		if (samples[i] > maxSample) maxSample = samples[i];
	}

	int peak = (maxSample < 0 ? -int(maxSample) : int(maxSample));
	const int negativePeak = (minSample < 0 ? -int(minSample) : int(minSample));
	if (negativePeak > peak) peak = negativePeak;
	if (peak == 0) peak = 1;

	const int centerY = height / 2;
	const double amplitude = (height > 2 ? (height / 2 - 1) : 1) / double(peak);

	RECT fillRect = { 0, 0, width, height };
	::FillRect(g_wavePlotterMemDC, &fillRect,
		(HBRUSH)::GetStockObject(DKGRAY_BRUSH));

	HPEN oldPen = (HPEN)::SelectObject(g_wavePlotterMemDC,
		::GetStockObject(DC_PEN));
	::SetDCPenColor(g_wavePlotterMemDC, ::GetSysColor(COLOR_HIGHLIGHTTEXT));

	for (int x = 0; x < width; ++x) {
		size_t first = (size_t)x * sampleCount / (size_t)width;
		if (first >= sampleCount)
			break;

		size_t last = ((size_t)(x + 1) * sampleCount + width - 1) /
			(size_t)width;
		if (last <= first)
			last = first + 1;
		if (last > sampleCount)
			last = sampleCount;

		short bucketMin = samples[first];
		short bucketMax = samples[first];
		for (size_t i = first + 1; i < last; ++i) {
			if (samples[i] < bucketMin) bucketMin = samples[i];
			if (samples[i] > bucketMax) bucketMax = samples[i];
		}

		const int yTop = centerY - (int)(bucketMax * amplitude);
		const int yBottom = centerY - (int)(bucketMin * amplitude);
		::MoveToEx(g_wavePlotterMemDC, x, yTop, NULL);
		::LineTo(g_wavePlotterMemDC, x, yBottom + 1);
	}

	::SelectObject(g_wavePlotterMemDC, oldPen);
	g_wavePlotterHasFrame = true;
	::InvalidateRect(uwHwnd, NULL, FALSE);
}

LRESULT CMainFrame::OnResetAutoSkipTimerFromChildWnd(UINT uMsg, WPARAM wParam, LPARAM lParam, BOOL& bHandled)
{
	if (vAutoSkipInterval) {
		KillTimer(0);
		SetTimer(0, vAutoSkipInterval * 1000);
		// reset the time
		stTime.SetWindowText(_T("00:00:00"));
		tedPlayResetCycleCounter();
	}
	return 0L;
}

LRESULT CMainFrame::OnFileExit(WORD /*wNotifyCode*/, WORD /*wID*/, HWND /*hWndCtl*/, BOOL& /*bHandled*/)
{
	DestroyWindow();
	::PostQuitMessage(0);
	return 0L;
}

LRESULT CMainFrame::OnFileNew(WORD /*wNotifyCode*/, WORD /*wID*/, HWND /*hWndCtl*/, BOOL& /*bHandled*/)
{
	static unsigned int selFilter = 0;
	_TCHAR szFilter[] = _T("All supported formats (*.tmf;*.c8m;*.prg;*.sid)\0"
						   "*.tmf;*.c8m;*.prg;*.sid\0"
						   "TED tunes (*.tmf;*.c8m;*.prg)\0"
						   "*.tmf;*.c8m;*.prg\0"
						   "SID tunes (*.sid)\0*.sid\0"
						   "All Files (*.*)\0*.*\0\0");
	WTL::CFileDialog wndFileDialog ( TRUE, NULL, NULL, 
		OFN_FILEMUSTEXIST | OFN_HIDEREADONLY | OFN_EXPLORER, 
		szFilter, m_hWnd );

	wndFileDialog.m_ofn.nFilterIndex = selFilter;
	if (IDOK == wndFileDialog.DoModal() ) {
		_TCHAR tmp[MAX_PATH];

		_tcscpy(tmp, wndFileDialog.m_szFileName);
		selFilter = wndFileDialog.m_ofn.nFilterIndex;
		stTime.SetWindowText(_T("00:00:00"));
		tedplayMain(tmp, NULL);
		UpdateSubsong();
	}

	//CFileOpenDialog dialog;
	//if (IDOK == dialog.DoModal()) {
	//	CString filePath;
	//	COM_VERIFY(dialog.GetFilePath(filePath));
	//	// Use file here...
	//}
	return 0L;
}

LRESULT CMainFrame::OnFileSaveToWav(WORD /*wNotifyCode*/, WORD /*wID*/, HWND /*hWndCtl*/, BOOL& /*bHandled*/)
{
	_TCHAR szFilter[] = _T("WAV files (*.wav)\0"
						   "*.wav\0"
						   "All Files (*.*)\0*.*\0\0");
	WTL::CFileDialog wndFileDialog( FALSE, NULL, NULL, 
		OFN_HIDEREADONLY | OFN_EXPLORER, 
		szFilter, m_hWnd);
	bool isChecked = ::GetMenuState(GetMenu(), 
		IDM_FILE_CREATEWAV, MF_BYCOMMAND) == MF_CHECKED;
	if (!isChecked) {
		bool wasPlaying = tedPlayGetState() == 1;
		if (wasPlaying) tedplayPause();
		if (IDOK == wndFileDialog.DoModal() ) {
			std::string filename = wndFileDialog.m_szFileName;
			PTSTR ext = ::PathFindExtension(filename.c_str()); 
			if (!*ext)
				filename += _T(".wav");
			if (tedPlayCreateWav(filename.c_str()))
				CheckMenuItem(GetMenu(), IDM_FILE_CREATEWAV, MF_CHECKED);
		}
		if (wasPlaying) tedplayPlay();
	} else {
		tedPlayCloseWav();
		CheckMenuItem(GetMenu(), IDM_FILE_CREATEWAV, MF_UNCHECKED);
	}
	return 0L;
}

LRESULT CMainFrame::OnFileProperties(WORD /*wNotifyCode*/, WORD /*wID*/, HWND /*hWndCtl*/, BOOL& /*bHandled*/)
{
	CPropertiesDlg dlg;
	dlg.DoModal();
	return 0;
}

LRESULT CMainFrame::OnViewPlaylist(WORD /*wNotifyCode*/, WORD /*wID*/, HWND /*hWndCtl*/, BOOL& /*bHandled*/)
{
	if (!playListViewDialog.IsWindowVisible()) {
		playListViewDialog.ShowWindow(SW_SHOWNOACTIVATE);
		::CheckMenuItem(GetMenu(), IDM_VIEW_PLAYLIST, MF_CHECKED);
	} else {
		playListViewDialog.ShowWindow(SW_HIDE);
		::CheckMenuItem(GetMenu(), IDM_VIEW_PLAYLIST, MF_UNCHECKED);
	}
	return 0;
}

// file name sent by a second instance started from the shell
LRESULT CMainFrame::OnCopyData(UINT /*uMsg*/, WPARAM /*wParam*/, LPARAM lParam, BOOL& /*bHandled*/)
{
	COPYDATASTRUCT *cds = (COPYDATASTRUCT *) lParam;
	_TCHAR namebuffer[MAX_PATH];

	if (!cds || cds->dwData != 0x54454450 || !cds->cbData || cds->cbData > MAX_PATH)
		return FALSE;
	memcpy(namebuffer, cds->lpData, cds->cbData);
	namebuffer[MAX_PATH - 1] = 0;
	stTime.SetWindowText(_T("00:00:00"));
	if (tedplayMain(namebuffer, NULL))
		return FALSE;
	UpdateSubsong();
	if (IsIconic())
		ShowWindow(SW_RESTORE);
	::SetForegroundWindow(m_hWnd);
	return TRUE;
}

LRESULT CMainFrame::OnDropFiles(UINT /*uMsg*/, WPARAM wParam, LPARAM /*lParam*/, BOOL& bHandled)
{
	HDROP hDrop = (HDROP) wParam;
	_TCHAR namebuffer[MAX_PATH];

	::DragQueryFile(hDrop, 0, namebuffer, MAX_PATH);
	if (tedplayMain(namebuffer, NULL)) 
		return 1;
	UpdateSubsong();
	::DragFinish(hDrop);
	::SetForegroundWindow(m_hWnd);
	return 0;
}

LRESULT CMainFrame::OnUpdateSongFromChildWnd(UINT uMsg, WPARAM wParam, LPARAM lParam, BOOL& bHandled)
{
	UpdateSubsong();
	return 0;
}

LRESULT CMainFrame::OnAppAbout(WORD /*wNotifyCode*/, WORD /*wID*/, HWND /*hWndCtl*/, BOOL& /*bHandled*/)
{
	CAboutDlg dlg;
	dlg.DoModal();
	return 0;
}

void CMainFrame::enableButtons(unsigned int mask)
{
	btnPrev.EnableWindow(mask & 1);
	btnNext.EnableWindow(mask & 2);
	btnPlay.EnableWindow(mask & 4);
	btnPause.EnableWindow(mask & 8);
	btnStop.EnableWindow(mask & 0x10);
}

unsigned int CMainFrame::getButtonStates()
{
	unsigned int state;
	state = btnPrev.IsWindowEnabled() & 1;
	state |= (btnNext.IsWindowEnabled() << 1) & 2;
	state |= (btnPlay.IsWindowEnabled() << 2) & 4;
	state |= (btnPause.IsWindowEnabled() << 3) & 8;
	state |= (btnStop.IsWindowEnabled() << 4) & 0x10;
	return state;
}

void CMainFrame::UpdateSubsong()
{
	unsigned int c, t;
	_TCHAR txt[512];

	PsidHeader psid = getPsidHeader();

	_tcscpy(txt, psid.fileName.c_str());
	// strip path from file name
	PathStripPath(txt);
	// prepare window title
	std::string title(APPNAME);
	title += " - ";
	title += txt;
	SetWindowText(title.c_str());

	stAuthor.SetWindowText(psid.author);
	stTitle.SetWindowText(psid.title);
	stCopyright.SetWindowText(psid.copyright);

	tedPlayGetSongs(c, t);
	if (t) {
		_stprintf(txt, _T("%u of %u"), c, t);
		stSubsong.SetWindowText(txt);
		SetTimer(1, UPDATE_FREQ_MS);
	} else {
		stSubsong.SetWindowText(_T(""));
		stTime.SetWindowText(_T(""));
		KillTimer(1);
	}
	if (getPsidHeader().tracks > 1)
		enableButtons(0x1f - 4);
	else
		enableButtons(0x1c - 4);
}

LRESULT CMainFrame::OnClickedPrev(WORD /*wNotifyCode*/, WORD /*wID*/, HWND /*hWndCtl*/, BOOL& bHandled)
{
	tedplayPause();
	if (psidChangeTrack(-1)) {
		UpdateSubsong();
		OnResetAutoSkipTimerFromChildWnd(0, 0, 0, bHandled);
	}
	tedplayPlay();
	return 0L;
}

LRESULT CMainFrame::OnClickedNext(WORD /*wNotifyCode*/, WORD /*wID*/, HWND /*hWndCtl*/, BOOL& bHandled)
{
	tedplayPause();
	if (psidChangeTrack(+1)) {
		UpdateSubsong();
		OnResetAutoSkipTimerFromChildWnd(0, 0, 0, bHandled);
	}
	tedplayPlay();
	return 0L;
}

LRESULT CMainFrame::OnClickedPlay(WORD /*wNotifyCode*/, WORD /*wID*/, HWND /*hWndCtl*/, BOOL& /*bHandled*/)
{
	tedplayPlay();
	UpdateSubsong();
	unsigned int bmask = getButtonStates() & ~(4 + 8);
	enableButtons(bmask | 8);

	// restart auto-skip timer
	KillTimer(0);
	if (vAutoSkipInterval)
		SetTimer(0, vAutoSkipInterval * 1000);
	return 0L;
}

LRESULT CMainFrame::OnClickedPause(WORD /*wNotifyCode*/, WORD /*wID*/, HWND /*hWndCtl*/, BOOL& /*bHandled*/)
{
	tedplayPause();
	unsigned int bmask = getButtonStates() & ~(4 + 8);
	enableButtons(bmask | 4);
	return 0L;
}

LRESULT CMainFrame::OnClickedStop(WORD /*wNotifyCode*/, WORD /*wID*/, HWND /*hWndCtl*/, BOOL& /*bHandled*/)
{
	tedplayStop();
	g_wavePlotterWasPlaying = false;
	ClearWavePlotterBackBuffer();
	unsigned int bmask = getButtonStates() & ~(4 + 8 + 0x10);
	enableButtons(bmask | 4);
	// reset the time
	stTime.SetWindowText(_T("00:00:00"));
	tedPlayResetCycleCounter();
	return 0L;
}

LRESULT CMainFrame::OnCheckBox1Clicked(WORD wNotifyCode, WORD wID, HWND hWndCtl, BOOL& bHandled)
{
	unsigned int enabled = cbChannels[0].GetCheck();
	bool wasPlaying = tedPlayGetState() == 1;
	if (wasPlaying) tedplayPause();
	tedPlayChannelEnable(0, !!enabled);
	if (wasPlaying) tedplayPlay();
	bHandled = TRUE;
	return 0L;
}

LRESULT CMainFrame::OnCheckBox2Clicked(WORD wNotifyCode, WORD /*wID*/, HWND hWndCtl, BOOL& bHandled)
{
	unsigned int enabled = cbChannels[1].GetCheck();
	bool wasPlaying = tedPlayGetState() == 1;
	if (wasPlaying) tedplayPause();
	tedPlayChannelEnable(1, !!enabled);
	if (wasPlaying) tedplayPlay();
	bHandled = TRUE;
	return 0L;
}

LRESULT CMainFrame::OnBnClickedCheck3(WORD /*wNotifyCode*/, WORD /*wID*/, HWND /*hWndCtl*/, BOOL& bHandled)
{
	unsigned int enabled = cbChannels[2].GetCheck();
	bool wasPlaying = tedPlayGetState() == 1;
	if (wasPlaying) tedplayPause();
	tedPlayChannelEnable(2, !!enabled);
	if (wasPlaying) tedplayPlay();
	bHandled = TRUE;
	return 0;
}

LRESULT CMainFrame::OnFileMemDump(WORD /*wNotifyCode*/, WORD /*wID*/, HWND /*hWndCtl*/, BOOL& /*bHandled*/)
{
	static unsigned int s = 0;
	_TCHAR name[256];
	_stprintf(name, _T("dump%04X.bin"), s++);
	dumpMem(name);
	return 0L;
}

LRESULT CMainFrame::OnToolsResetplayer(WORD /*wNotifyCode*/, WORD /*wID*/, HWND /*hWndCtl*/, BOOL& bHandled)
{
	tedplayPlay();
	machineReset();
	machineDoSomeFrames(25);
	OnClickedStop(0, 0, 0, bHandled);
	UpdateSubsong();
	return 0;
}

LRESULT CMainFrame::OnToolsSetSid(WORD /*wNotifyCode*/, WORD wID, HWND /*hWndCtl*/, BOOL& /*bHandled*/)
{
	bool wasPlaying = tedPlayGetState() == 1;
	if (wasPlaying) tedplayPause();
	if (wID == ID_TOOLS_DISABLESID) {
		tedPlaySidEnable(0, 0);
		::CheckMenuItem(GetMenu(), ID_TOOLS_DISABLESID, MF_CHECKED);
		::CheckMenuItem(GetMenu(), ID_TOOLS_SID_YAPE, MF_UNCHECKED);
		::CheckMenuItem(GetMenu(), ID_TOOLS_SID_RESID, MF_UNCHECKED);
	} else {
		unsigned int type = wID - ID_TOOLS_DISABLESID;
		unsigned int enabled = cbChannels[0].GetCheck();
		enabled = enabled|(cbChannels[1].GetCheck() << 1);
		enabled = enabled|(cbChannels[2].GetCheck() << 2);
		unsigned int r = tedPlaySidEnable(type, ~enabled);
		::CheckMenuItem(GetMenu(), ID_TOOLS_DISABLESID, MF_UNCHECKED);
		::CheckMenuItem(GetMenu(), ID_TOOLS_SID_YAPE, MF_UNCHECKED);
		::CheckMenuItem(GetMenu(), ID_TOOLS_SID_RESID, MF_UNCHECKED);
		::CheckMenuItem(GetMenu(), ID_TOOLS_DISABLESID + r, MF_CHECKED);
	}
	if (wasPlaying) tedplayPlay();
	return 0;
}

LRESULT CMainFrame::OnToolsOptions(WORD /*wNotifyCode*/, WORD /*wID*/, HWND /*hWndCtl*/, BOOL& /*bHandled*/)
{
	static unsigned int lastPage = 0;
	CPropSheet cos(_T("Options"), lastPage);
	
	unsigned int audioLatency = cos.propPageAudio.vLatency;
	unsigned int audioSamplingRate = cos.propPageAudio.vSamplingRate;
	unsigned int audioFilterOrder = cos.propPageAudio.vFilterOrder;

	bool wasPlaying = tedPlayGetState() == 1;
	if (wasPlaying) tedplayPause();

	cos.propPageAudio.vAutoSkipInterval = vAutoSkipInterval;
	if (IDOK == cos.DoModal()) {
		bool restartReqd = (audioLatency != cos.propPageAudio.vLatency) 
			|| (audioSamplingRate != cos.propPageAudio.vSamplingRate);
		// filter order changed, update registry, reinit filter kernel
		if (audioFilterOrder != cos.propPageAudio.vFilterOrder) {
			audioFilterOrder = cos.propPageAudio.vFilterOrder;
			setRegistryValue(_T("FilterOrder"), audioFilterOrder);
			tedPlaySetFilterOrder(audioFilterOrder);
		}
		if (audioSamplingRate != cos.propPageAudio.vSamplingRate) {
			audioSamplingRate = cos.propPageAudio.vSamplingRate;
			setRegistryValue(_T("SampleRate"), audioSamplingRate);
		}
		if (audioLatency != cos.propPageAudio.vLatency) {
			audioLatency = cos.propPageAudio.vLatency;
			setRegistryValue(_T("BufferLengthInMsec"), audioLatency);
		}
		if (vAutoSkipInterval != cos.propPageAudio.vAutoSkipInterval) {
			vAutoSkipInterval = cos.propPageAudio.vAutoSkipInterval;
			KillTimer(0);
			if (vAutoSkipInterval)
				SetTimer(0, vAutoSkipInterval * 1000);
		}
		if (restartReqd) {
			MessageBox(_T("For the changes to take effect you must restart the application!"), _T("Warning!"), 
				MB_OK | MB_ICONINFORMATION);
		} else {
			//
		}
	}
	if (wasPlaying) tedplayPlay();
	return 0L;
}

LRESULT CMainFrame::OnTedchannel1waveformSquarewave(WORD /*wNotifyCode*/, WORD wID, HWND /*hWndCtl*/, BOOL& /*bHandled*/)
{
	CheckMenuItem(GetMenu(), ID_TEDCHANNEL1_SQUAREWAVE + tedPlayGetWaveform(0) - 1, MF_UNCHECKED);
	bool wasPlaying = tedPlayGetState() == 1;
	if (wasPlaying) tedplayPause();
	tedPlaySetWaveform(0, wID - ID_TEDCHANNEL1_SQUAREWAVE + 1);
	if (wasPlaying) tedplayPlay();
	CheckMenuItem(GetMenu(), wID, MF_CHECKED);
	return 0;
}

LRESULT CMainFrame::OnTedchannel2Squarewave(WORD /*wNotifyCode*/, WORD wID, HWND /*hWndCtl*/, BOOL& /*bHandled*/)
{
	CheckMenuItem(GetMenu(), ID_TEDCHANNEL2_SQUAREWAVE + tedPlayGetWaveform(1) - 1, MF_UNCHECKED);
	bool wasPlaying = tedPlayGetState() == 1;
	if (wasPlaying) tedplayPause();
	tedPlaySetWaveform(1, wID - ID_TEDCHANNEL2_SQUAREWAVE + 1);
	if (wasPlaying) tedplayPlay();
	CheckMenuItem(GetMenu(), wID, MF_CHECKED);
	return 0;
}

LRESULT CMainFrame::OnViewShowwaveplotter(WORD /*wNotifyCode*/, WORD /*wID*/, HWND /*hWndCtl*/, BOOL& /*bHandled*/)
{
	HWND wpHwnd = GetDlgItem(IDC_WAVEOUT);
	BOOL wasVisible = ::IsWindowVisible(wpHwnd);

	if (wasVisible) {
		::ShowWindow(wpHwnd, SW_HIDE);
	} else {
		::ShowWindow(wpHwnd, SW_SHOWNA);
	}
	::CheckMenuItem(GetMenu(), ID_VIEW_SHOWWAVEPLOTTER, wasVisible ? MF_UNCHECKED : MF_CHECKED);
	return 0;
}

LRESULT CMainFrame::OnSetSidModel(WORD /*wNotifyCode*/, WORD wID, HWND /*hWndCtl*/, BOOL& /*bHandled*/)
{
	unsigned int selection = GetMenuState(GetMenu(), ID_SIDMODEL_FORCE6581, MF_BYCOMMAND) == MF_CHECKED ? 1 : 0 +
		GetMenuState(GetMenu(), ID_SIDMODEL_FORCE8580, MF_BYCOMMAND) == MF_CHECKED ? 2 : 0;
	::CheckMenuItem(GetMenu(), ID_SIDMODEL_AUTO + selection, MF_UNCHECKED);
	::CheckMenuItem(GetMenu(), wID, MF_CHECKED);

	tedPlaySidModelSelection(wID - ID_SIDMODEL_AUTO);

	return 0;
}

LRESULT CMainFrame::OnViewShowscreen(WORD /*wNotifyCode*/, WORD /*wID*/, HWND /*hWndCtl*/, BOOL& /*bHandled*/)
{
	CScreenDlg scrnDlg;
	scrnDlg.DoModal();
	return 0;
}
