/*
 * Copyright (C) Volition, Inc. 1999.  All rights reserved.
 *
 * All source code herein is the property of Volition, Inc. You may not sell
 * or otherwise commercially exploit the source or things you created based on the
 * source.
 *
 */



#include "stdafx.h"
#include "FRED.h"

#include "MainFrm.h"
#include "FREDDoc.h"
#include "FREDView.h"
#include "EventEditor.h"
#include "MessageEditorDlg.h"
#include "ShipClassEditorDlg.h"
#include "MissionNotesDlg.h"
#include "Grid.h"
#include "Management.h"
#include "AsteroidEditorDlg.h"
#include "ReinforcementEditorDlg.h"
#include "StarfieldEditor.h"
#include "PlayerStartEditor.h"

#include "species_defs/species_defs.h"
#include "iff_defs/iff_defs.h"
#include "prop/prop.h"

#include "mcpserver.h"
#include "mcp_mission_tools.h"
#include "mcp_sexp_forest.h"
#include "mod_table/mod_table.h"
#include "management.h"
#include "ship/ship.h"
#include "fredrender.h"
#include "mission/missionparse.h"
#include "mission/missionmessage.h"
#include "missioneditor/missionsave.h"
#include "eventeditor.h"
#include "missiongoalsdlg.h"
#include "missioncutscenesdlg.h"
#include "cmdbrief.h"
#include "FictionViewerDlg.h"
#include "ai/ai.h"
#include "ai/ai_profiles.h"
#include "sound/ds.h"

#ifdef _DEBUG
#undef THIS_FILE
static char THIS_FILE[] = __FILE__;
#endif

IMPLEMENT_DYNCREATE(CMainFrame, CFrameWnd)

BEGIN_MESSAGE_MAP(CMainFrame, CFrameWnd)
	ON_MESSAGE(WM_MENU_POPUP_EDIT, OnMenuPopupTest)
	ON_MESSAGE(WM_MCP_TOOL_CALL, OnMcpToolCall)
	ON_CBN_SELCHANGE(ID_NEW_SHIP_TYPE, OnNewShipTypeChange)

	//{{AFX_MSG_MAP(CMainFrame)
	ON_WM_CREATE()
	ON_COMMAND(ID_FILE_MISSIONNOTES, OnFileMissionnotes)
	ON_WM_LBUTTONUP()
	ON_WM_DESTROY()
	ON_COMMAND(ID_VIEW_STATUS_BAR, OnViewStatusBar)
	ON_UPDATE_COMMAND_UI(ID_VIEW_STATUS_BAR, OnUpdateViewStatusBar)
	ON_UPDATE_COMMAND_UI(ID_INDICATOR_LEFT, OnUpdateLeft)
	ON_UPDATE_COMMAND_UI(ID_INDICATOR_RIGHT, OnUpdateRight)
	ON_COMMAND(ID_MIKE_GRIDCONTROL, OnMikeGridcontrol)
	ON_COMMAND(IDR_MENU_POPUP_TOGGLE1, OnMenuPopupToggle1)
	ON_UPDATE_COMMAND_UI(IDR_MENU_POPUP_TOGGLE1, OnUpdateMenuPopupToggle1)
	ON_WM_RBUTTONDOWN()
	ON_WM_CLOSE()
	ON_WM_ENDSESSION()
	ON_WM_INITMENU()
	ON_COMMAND(ID_HELP_FINDER, OnFredHelp)
	ON_COMMAND(ID_HELP, OnFredHelp)
	//ON_COMMAND(ID_CONTEXT_HELP, OnFredHelp)
	//ON_COMMAND(ID_DEFAULT_HELP, OnFredHelp)
	//}}AFX_MSG_MAP
	// Global help commands
END_MESSAGE_MAP()

#define FRED_HELP_URL "\\data\\freddocs\\index.html"

static UINT indicators[] =
{
	ID_SEPARATOR,           // status line indicator
	ID_SEPARATOR,
	ID_SEPARATOR,
	ID_INDICATOR_MODIFIED,
	ID_SEPARATOR,
	//	ID_INDICATOR_LEFT,
	//	ID_INDICATOR_RIGHT,
	//	ID_INDICATOR_CAPS,
	//	ID_INDICATOR_NUM,
	//	ID_INDICATOR_SCRL,
};

CMainFrame *Fred_main_wnd;
color_combo_box m_new_ship_type_combo_box;
size_t ship_type_combo_box_size = 0;
color_combo_box_prop m_new_prop_type_combo_box;
size_t prop_type_combo_box_size = 0;
int Toggle1_var = 0;
CPoint Global_point2;

CStatic m_ship_label;
CStatic m_prop_label;

CWnd* McpEditorInfo::getCWndPtr() const
{
	return persistent ? std::get<CWnd*>(handle) : *std::get<CWnd**>(handle);
}

const McpEditorInfo g_editor_info[] =
{
	{ &Ship_editor_dialog,     "ship",          "Ship Editor",       true  },
	{ &Wing_editor_dialog,     "wing",          "Wing Editor",       true  },
	{ &Prop_editor_dialog,     "prop",          "Props Editor",      true  },
	{ &Waypoint_editor_dialog, "waypoint",      "Waypoint Editor",   true  },
	{ &Jumpnode_editor_dialog, "jump node",     "Jump Node Editor",  true  },
	{ &Music_player_dialog,    "music player",  "Music Player",      true  },

	{ (CWnd**)&Briefing_dialog,     "briefing",         "Briefing Editor",         false },
	{ (CWnd**)&Debriefing_dialog,   "debriefing",       "Debriefing Editor",       false },
	{ (CWnd**)&Bg_bitmap_dialog,    "background",       "Background Editor",       false },
	{ (CWnd**)&Event_editor_dlg,    "event",            "Event Editor",            false },
	{ (CWnd**)&Goal_editor_dlg,     "goal",             "Goals Editor",            false },
	{ (CWnd**)&Message_editor_dlg,  "message",          "Message Editor",          false },
	{ (CWnd**)&Cutscene_editor_dlg, "cutscene",         "Cutscene Editor",         false },
	{ (CWnd**)&Cmd_brief_dlg,       "command briefing", "Command Briefing Editor", false },
	{ (CWnd**)&Fiction_viewer_dlg,  "fiction viewer",   "Fiction Viewer Editor",   false },

	{ (CWnd**)&Mission_notes_dlg,        "mission notes",    "Mission Notes",            false },
	{ (CWnd**)&Grid_dlg,                 "grid",             "Grid Control",             false },
	{ (CWnd**)&Asteroid_editor_dlg,      "asteroid",         "Asteroid Editor",          false },
	{ (CWnd**)&Reinforcement_editor_dlg, "reinforcement",    "Reinforcement Editor",     false },
	{ (CWnd**)&Starfield_editor_dlg,     "starfield",        "Starfield Editor",         false },
	{ (CWnd**)&Player_start_editor_dlg,  "player start",     "Player Start Editor",      false },
};
const size_t g_editor_info_count = sizeof(g_editor_info) / sizeof(McpEditorInfo);

/**
 * @brief Launches the default browser to open the given URL
 */
bool url_launch(const char *url);


#ifdef _DEBUG
void CMainFrame::AssertValid() const {
	CFrameWnd::AssertValid();
}

void CMainFrame::Dump(CDumpContext& dc) const {
	CFrameWnd::Dump(dc);
}
#endif // _DEBUG

CMainFrame::CMainFrame() {}

CMainFrame::~CMainFrame() {}

void CMainFrame::init_tools()
{
	// some bizarre Volition check:
	static int count = 0;
	count++;
	if (count == 1) {
		return;
	} else if (count >= 3) {
		Warning(LOCATION, "CMainFrame::init_tools was called more than twice!  Trace out and fix.");
		return;
	}

    for (auto it = Ship_info.cbegin(); it != Ship_info.cend(); ++it) {
        // don't add the pirate ship
        if (it->flags[Ship::Info_Flags::No_fred]) {
            //m_new_ship_type_combo_box.AddString("");
            continue;
        } else {
            m_new_ship_type_combo_box.AddString(it->name);
            m_new_ship_type_combo_box.SetItemData((int)ship_type_combo_box_size, std::distance(Ship_info.cbegin(), it));
            ship_type_combo_box_size++;
        }
    }

	for (auto it = Prop_info.begin(); it != Prop_info.end(); ++it) {
		if (it->flags[Prop::Info_Flags::No_fred]) {
			continue;
		} else {
			m_new_prop_type_combo_box.AddString(it->name.c_str());
			m_new_prop_type_combo_box.SetItemData((int)prop_type_combo_box_size, std::distance(Prop_info.begin(), it));
			prop_type_combo_box_size++;
		}
	}

	// No valid props, so disable the dropdown
	if (prop_type_combo_box_size == 0) {
		m_new_prop_type_combo_box.EnableWindow(FALSE);
		m_prop_label.EnableWindow(FALSE);
	}

	Id_select_type_waypoint = ship_type_combo_box_size;
	Id_select_type_jump_node = ship_type_combo_box_size + 1;

	m_new_ship_type_combo_box.AddString("Waypoint");
	m_new_ship_type_combo_box.SetItemData(static_cast<int>(Id_select_type_waypoint), Ship_info.size());
	m_new_ship_type_combo_box.AddString("Jump Node");
	m_new_ship_type_combo_box.SetItemData(static_cast<int>(Id_select_type_jump_node), Ship_info.size() + 1);

	/*
	// now we want to sort special ships (mission disk) ----------------------
	highest_terran_index = 0;
	memset(ship_name, 0, 256);
	while(m_new_ship_type_combo_box.GetLBText(highest_terran_index, ship_name) != CB_ERR){
	ship_index = ship_info_lookup(ship_name);
	if((ship_index < 0) || (ship_index >= Num_ship_classes) || (Ship_info[ship_index].species != 0)){
	break;
	}
	highest_terran_index++;
	}
	*/
	m_new_ship_type_combo_box.SetCurSel(0);
	m_new_prop_type_combo_box.SetCurSel(0);
}

// The modeless editors are allocated on the heap and only delete themselves when they are closed, so any that
// are still open when FRED exits must be deleted here.  Their DestroyWindow() overrides clear the global pointer.
template <typename T>
static void destroy_modeless_editor(T *&dlg)
{
	if (dlg == nullptr)
		return;

	T *ptr = dlg;
	ptr->DestroyWindow();
	delete ptr;
	dlg = nullptr;
}

void CMainFrame::OnClose()
{
	// CFrameWnd::OnClose() doesn't provide a way for the caller to tell that the close has been cancelled,
	// so let's extract that particular logic and do it manually here
	if (!FREDDoc_ptr->SaveModified())
		return;

	// and now if we *are* closing, prevent the dialog from coming up
	FREDDoc_ptr->SetModifiedFlag(FALSE);

	// Stop MCP server before window destruction to prevent races
	// with mongoose threads accessing Fred_main_wnd
	mcp_server_stop();

	// do the closing stuff
	theApp.write_ini_file();
	SaveBarState("Tools state");

	// SaveModified has already closed these editors; this only matters if one is ever left open
	destroy_modeless_editor(Event_editor_dlg);
	destroy_modeless_editor(Message_editor_dlg);
	destroy_modeless_editor(Briefing_dialog);
	destroy_modeless_editor(Debriefing_dialog);
	destroy_modeless_editor(Bg_bitmap_dialog);

	CFrameWnd::OnClose();
	fred_shutdown();
}

void CMainFrame::OnEndSession(BOOL bEnding)
{
	// a cancelled log-off leaves FRED running, with the editors SaveModified closed for it
	if (!bEnding) {
		FREDDoc_ptr->reopen_closed_editors();
	}

	CFrameWnd::OnEndSession(bEnding);
}

int CMainFrame::OnCreate(LPCREATESTRUCT lpCreateStruct) {
	int z, zz;
	CRect rect;

	if (CFrameWnd::OnCreate(lpCreateStruct) == -1)
		return -1;

	if (!m_wndToolBar.Create(this) ||
		!m_wndToolBar.LoadToolBar(IDR_MAINFRAME)) {
		mprintf(("Failed to create toolbar\n"));
		return -1;      // fail to create
	}

	// Add static label for "Objects"
	int ship_label_index = m_wndToolBar.CommandToIndex(ID_NEW_SHIP_TYPE) - 1;
	m_wndToolBar.SetButtonInfo(ship_label_index, ID_STATIC_SHIP_LABEL, TBBS_SEPARATOR, 70);
	m_wndToolBar.GetItemRect(ship_label_index, &rect);
	rect.top = 3;
	rect.bottom = rect.top + 20;
	if (!m_ship_label.Create(_T("Objects"), WS_VISIBLE | WS_CHILD, rect, &m_wndToolBar)) {
		mprintf(("Failed to create 'Objects' label\n"));
		return -1;
	}

	// Create the objects combo box
	z = m_wndToolBar.CommandToIndex(ID_NEW_SHIP_TYPE);
	Assert(z != -1);
	m_wndToolBar.SetButtonInfo(z, ID_NEW_SHIP_TYPE, TBBS_SEPARATOR, 230);

	// Design guide advises 12 pixel gap between combos and buttons
	//	m_wndToolBar.SetButtonInfo(1, ID_SEPARATOR, TBBS_SEPARATOR, 12);
	m_wndToolBar.GetItemRect(z, &rect);
	rect.top = 3;
	rect.bottom = rect.top + 550;
	if (!m_new_ship_type_combo_box.Create(CBS_DROPDOWNLIST | WS_VISIBLE | WS_VSCROLL | CBS_HASSTRINGS | LBS_OWNERDRAWFIXED,
		rect, &m_wndToolBar, ID_NEW_SHIP_TYPE)) {
		mprintf(("Failed to create new ship type combo-box\n"));
		return FALSE;
	}

	// Add static label for "Props"
	int prop_label_index = m_wndToolBar.CommandToIndex(ID_NEW_PROP_TYPE) - 1;
	m_wndToolBar.SetButtonInfo(prop_label_index, ID_STATIC_PROP_LABEL, TBBS_SEPARATOR, 60);
	m_wndToolBar.GetItemRect(prop_label_index, &rect);
	rect.top = 3;
	rect.bottom = rect.top + 20;
	if (!m_prop_label.Create(_T("Props"), WS_VISIBLE | WS_CHILD, rect, &m_wndToolBar)) {
		mprintf(("Failed to create 'Props' label\n"));
		return -1;
	}

	// Create the props combo box
	zz = m_wndToolBar.CommandToIndex(ID_NEW_PROP_TYPE);
	Assert(zz != -1);
	m_wndToolBar.SetButtonInfo(zz, ID_NEW_PROP_TYPE, TBBS_SEPARATOR, 230);

	// Design guide advises 12 pixel gap between combos and buttons
	//	m_wndToolBar.SetButtonInfo(1, ID_SEPARATOR, TBBS_SEPARATOR, 12);
	m_wndToolBar.GetItemRect(zz, &rect);
	rect.top = 3;
	rect.bottom = rect.top + 550;
	if (!m_new_prop_type_combo_box.Create(CBS_DROPDOWNLIST | WS_VISIBLE | WS_VSCROLL | CBS_HASSTRINGS | LBS_OWNERDRAWFIXED,
		rect, &m_wndToolBar, ID_NEW_PROP_TYPE)) {
		mprintf(("Failed to create new prop type combo-box\n"));
		return FALSE;
	}

	/*	if (!m_wndStatusBar.Create(this) ||
			!m_wndStatusBar.SetIndicators(indicators,
			sizeof(indicators)/sizeof(UINT)))
			{
			mprintf(("Failed to create status bar\n"));
			return -1;      // fail to create
			}
			*/

	/*	if (!m_wndStatusBar.Create(this,
			WS_CHILD | WS_VISIBLE | CBRS_BOTTOM, ID_MY_STATUS_BAR) ||
			!m_wndStatusBar.SetIndicators(indicators, sizeof(indicators)/sizeof(UINT)))*/

	if (!m_wndStatusBar.Create(this) ||
		!m_wndStatusBar.SetIndicators(indicators, sizeof(indicators) / sizeof(UINT))) {
		mprintf(("Failed to create status bar\n"));
		return -1;

	} else {
		m_wndStatusBar.SetPaneInfo(0, 0, SBPS_STRETCH, 0);
		m_wndStatusBar.SetPaneInfo(1, 0, SBPS_NORMAL, 80);
		m_wndStatusBar.SetPaneInfo(2, 0, SBPS_NORMAL, 180);
		//		m_wndStatusBar.SetPaneInfo(3, 0, SBPS_NORMAL, 100);
		m_wndStatusBar.SetPaneInfo(4, 0, SBPS_NORMAL, 130);
	}

	// TODO: Remove this if you don't want tool tips or a resizeable toolbar
	m_wndToolBar.SetBarStyle(m_wndToolBar.GetBarStyle() |
							 CBRS_TOOLTIPS | CBRS_FLYBY | CBRS_SIZE_DYNAMIC);

	// TODO: Delete these three lines if you don't want the toolbar to
	//  be dockable
	m_wndToolBar.EnableDocking(CBRS_ALIGN_TOP | CBRS_ALIGN_BOTTOM);
	EnableDocking(CBRS_ALIGN_ANY);
	DockControlBar(&m_wndToolBar);

	Fred_main_wnd = this;
	Ship_editor_dialog.Create();
	Prop_editor_dialog.Create();
	Wing_editor_dialog.Create();
	Waypoint_editor_dialog.Create();
	Jumpnode_editor_dialog.Create();
	Music_player_dialog.Create();
	init_tools();
	LoadBarState("Tools state");
	return 0;
}

void CMainFrame::OnDestroy() {
	Fred_main_wnd = NULL;
	CFrameWnd::OnDestroy();
}

void CMainFrame::apply_menu_layout(bool classic)
{
	CMenu menu;
	if (!menu.LoadMenu(classic ? IDR_MAINMENU_CLASSIC : IDR_MAINMENU))
		return;

	// grab the menu currently on the frame so we can free it after the swap
	CMenu *old_menu = GetMenu();

	SetMenu(&menu);
	m_hMenuDefault = menu.GetSafeHmenu();	// keep MFC's fallback handle in sync so the bar isn't reverted later
	menu.Detach();							// the frame now owns the new menu

	// destroy the menu we just replaced to avoid a GDI leak
	if (old_menu != nullptr && old_menu->GetSafeHmenu() != nullptr)
		old_menu->DestroyMenu();

	DrawMenuBar();
}

void CMainFrame::OnFileMissionnotes() {
	CMissionNotesDlg	dlg;

	dlg.DoModal();
}

void CMainFrame::OnFredHelp() {
	// try included documentation
	auto res = cf_find_file_location("index.html", CF_TYPE_FREDDOCS);

	// We need an actual file location so VP files are not valid
	if (res.found) {
		if (res.offset == 0) {
			url_launch(res.full_name.c_str());
			return;
		}
	}

	// try online as a fallback
	url_launch("https://fredzone.hard-light.net/freddocs/");
}

void CMainFrame::OnInitMenu(CMenu* pMenu) {
	int i;
	CString str;
	extern SCP_vector<int> ID_SHOW_IFF;

	if (Undo_available && !FREDDoc_ptr->undo_desc[1].IsEmpty())
		str = "Undo " + FREDDoc_ptr->undo_desc[1] + "\tCtrl+Z";
	else
		str = "Undo\tCtrl+Z";

	if (pMenu->GetMenuState(ID_EDIT_UNDO, MF_BYCOMMAND) != -1)
		pMenu->ModifyMenu(ID_EDIT_UNDO, MF_BYCOMMAND, ID_EDIT_UNDO, str);

	// Goober5000 - do the IFF menu options
	for (i = 0; i < (int)ID_SHOW_IFF.size(); i++) {
		//This should eventually be properly dynamic as well
		if (i < (int)Iff_info.size()) {
			char text[NAME_LENGTH + 7];
			sprintf(text, "Show %s", Iff_info[i].iff_name);

			pMenu->ModifyMenu(ID_SHOW_IFF[i], MF_BYCOMMAND | MF_STRING, ID_SHOW_IFF[i], text);
		} else {
			pMenu->DeleteMenu(ID_SHOW_IFF[i], MF_BYCOMMAND);
		}
	}

	CFrameWnd::OnInitMenu(pMenu);
}

void CMainFrame::OnLButtonUp(UINT nFlags, CPoint point) {
	CFrameWnd::OnLButtonUp(nFlags, point);
}

LRESULT CMainFrame::OnMenuPopupTest(WPARAM wParam, LPARAM lParam) {
	CMenu	menu;
	CPoint	point;

	point = *((CPoint*) lParam);

	ClientToScreen(&point);

	menu.LoadMenu(IDR_MENU1);
	menu.GetSubMenu(0)->TrackPopupMenu(TPM_LEFTALIGN | TPM_RIGHTBUTTON, point.x, point.y, this);

	return 0L;
}

void CMainFrame::OnMenuPopupToggle1() {
	if (Toggle1_var == 0)
		Toggle1_var = 1;
	else
		Toggle1_var = 0;

}

void CMainFrame::OnMikeGridcontrol() {
	CGrid	dlg;

	dlg.DoModal();
}

void CMainFrame::OnNewShipTypeChange() {
	if (Fred_view_wnd)
		Fred_view_wnd->SetFocus();
}

void CMainFrame::OnRButtonDown(UINT nFlags, CPoint point) {
	Global_point2 = point;

	PostMessage(WM_MENU_POPUP_TEST, nFlags, (int) &Global_point2);
	CFrameWnd::OnRButtonDown(nFlags, point);
}

void CMainFrame::OnUpdateLeft(CCmdUI* pCmdUI) {
	pCmdUI->Enable(::GetKeyState(VK_LBUTTON) < 0);
}

void CMainFrame::OnUpdateMenuPopupToggle1(CCmdUI* pCmdUI) {
	pCmdUI->SetCheck(Toggle1_var);
}

void CMainFrame::OnUpdateRight(CCmdUI* pCmdUI) {
	pCmdUI->Enable(::GetKeyState(VK_RBUTTON) < 0);
}

void CMainFrame::OnUpdateViewStatusBar(CCmdUI* pCmdUI) {
	pCmdUI->SetCheck((m_wndStatusBar.GetStyle() & WS_VISIBLE) != 0);
}

void CMainFrame::OnViewStatusBar() {
	m_wndStatusBar.ShowWindow((m_wndStatusBar.GetStyle() & WS_VISIBLE) == 0);
	RecalcLayout();
}

BOOL CMainFrame::PreCreateWindow(CREATESTRUCT& cs) {
	// TODO: Modify the Window class or styles here by modifying
	//  the CREATESTRUCT cs

	return CFrameWnd::PreCreateWindow(cs);
}


int color_combo_box_prop::CalcMinimumItemHeight()
{
	int nResult = 1;

	if ((GetStyle() & (LBS_HASSTRINGS | LBS_OWNERDRAWFIXED)) == (LBS_HASSTRINGS | LBS_OWNERDRAWFIXED)) {
		CClientDC dc(this);
		CFont* pOldFont = dc.SelectObject(GetFont());
		TEXTMETRIC tm;
		Verify(dc.GetTextMetrics(&tm));
		dc.SelectObject(pOldFont);

		nResult = tm.tmHeight;
	}

	return nResult;
}

void color_combo_box_prop::DrawItem(LPDRAWITEMSTRUCT lpDrawItemStruct)
{
	int m_cyText = 24;
	CString strText;

	// You must override DrawItem and MeasureItem for LBS_OWNERDRAWVARIABLE
	Assert((GetStyle() & (LBS_OWNERDRAWFIXED | CBS_HASSTRINGS)) == (LBS_OWNERDRAWFIXED | CBS_HASSTRINGS));

	CDC* pDC = CDC::FromHandle(lpDrawItemStruct->hDC);

	if ((lpDrawItemStruct->itemID >= 0) && (lpDrawItemStruct->itemAction & (ODA_DRAWENTIRE | ODA_SELECT))) {
		prop_info* pip = nullptr;

		// get the ship class corresponding to this item, if any
		auto itemData = lpDrawItemStruct->itemData;
		if (itemData >= 0 && itemData < Prop_info.size()) {
			pip = &Prop_info[itemData];
		}

		int cyItem = GetItemHeight(lpDrawItemStruct->itemID);
		BOOL fDisabled = !IsWindowEnabled();

		COLORREF newTextColor = RGB(0x80, 0x80, 0x80); // light gray
		if (!fDisabled) {
			if (pip == nullptr)
				newTextColor = RGB(0, 0, 0);
			else {
				auto cinfo = prop_get_category(pip->category_index);
				if (cinfo != nullptr) {
					newTextColor = RGB(cinfo->list_color.red, cinfo->list_color.green, cinfo->list_color.blue);
				}
			}
		}

		COLORREF oldTextColor = pDC->SetTextColor(newTextColor);
		COLORREF newBkColor = GetSysColor(COLOR_WINDOW);
		COLORREF oldBkColor = pDC->SetBkColor(newBkColor);

		if (newTextColor == newBkColor) {
			newTextColor = RGB(0xC0, 0xC0, 0xC0); // dark gray
		}

		if (!fDisabled && ((lpDrawItemStruct->itemState & ODS_SELECTED) != 0)) {
			pDC->SetTextColor(GetSysColor(COLOR_HIGHLIGHTTEXT));
			pDC->SetBkColor(GetSysColor(COLOR_HIGHLIGHT));
		}

		if (m_cyText == 0) {
			Verify(cyItem >= CalcMinimumItemHeight());
		}

		if (pip != nullptr) {
			strText = _T(pip->name.c_str());
		} else {
			if (prop_type_combo_box_size == 0) {
				strText = _T("No props available");
			} else {
				strText = _T("Invalid index!");
			}
		}

		pDC->ExtTextOut(lpDrawItemStruct->rcItem.left,
			lpDrawItemStruct->rcItem.top + std::max(0, (cyItem - m_cyText) / 2),
			ETO_OPAQUE,
			&(lpDrawItemStruct->rcItem),
			strText,
			strText.GetLength(),
			NULL);

		pDC->SetTextColor(oldTextColor);
		pDC->SetBkColor(oldBkColor);
	}

	if ((lpDrawItemStruct->itemAction & ODA_FOCUS) != 0) {
		pDC->DrawFocusRect(&(lpDrawItemStruct->rcItem));
	}
}

void color_combo_box_prop::MeasureItem(LPMEASUREITEMSTRUCT)
{
	// You must override DrawItem and MeasureItem for LBS_OWNERDRAWVARIABLE
	Assert((GetStyle() & (LBS_OWNERDRAWFIXED | CBS_HASSTRINGS)) == (LBS_OWNERDRAWFIXED | CBS_HASSTRINGS));
}

int color_combo_box_prop::GetPropClass(int item_index)
{
	if (item_index < 0 || item_index >= GetCount())
		return -1;
	return (int)GetItemData(item_index);
}

int color_combo_box_prop::GetItemIndex(int prop_class)
{
	for (int i = 0; i < m_new_prop_type_combo_box.GetCount(); i++)
		if ((int)m_new_prop_type_combo_box.GetItemData(i) == prop_class)
			return i;
	return -1;
}


int color_combo_box::CalcMinimumItemHeight() {
	int nResult = 1;

	if ((GetStyle() & (LBS_HASSTRINGS | LBS_OWNERDRAWFIXED)) ==
		(LBS_HASSTRINGS | LBS_OWNERDRAWFIXED)) {
		CClientDC dc(this);
		CFont* pOldFont = dc.SelectObject(GetFont());
		TEXTMETRIC tm;
		Verify(dc.GetTextMetrics(&tm));
		dc.SelectObject(pOldFont);

		nResult = tm.tmHeight;
	}

	return nResult;
}

void color_combo_box::DrawItem(LPDRAWITEMSTRUCT lpDrawItemStruct) {
	int m_cyText = 24;
	CString strText;

	// You must override DrawItem and MeasureItem for LBS_OWNERDRAWVARIABLE
	Assert((GetStyle() & (LBS_OWNERDRAWFIXED | CBS_HASSTRINGS)) ==
		   (LBS_OWNERDRAWFIXED | CBS_HASSTRINGS));

	CDC* pDC = CDC::FromHandle(lpDrawItemStruct->hDC);

	if ((lpDrawItemStruct->itemID >= 0) && (lpDrawItemStruct->itemAction & (ODA_DRAWENTIRE | ODA_SELECT))) {
		ship_info* sip = nullptr;

		// get the ship class corresponding to this item, if any
		auto itemData = lpDrawItemStruct->itemData;
		if (itemData >= 0 && itemData < Ship_info.size())
			sip = &Ship_info[itemData];

		int cyItem = GetItemHeight(lpDrawItemStruct->itemID);
		BOOL fDisabled = !IsWindowEnabled();

		COLORREF newTextColor = RGB(0x80, 0x80, 0x80);  // light gray
		if (!fDisabled) {
			if (sip == nullptr)
				newTextColor = RGB(0, 0, 0);
			else {
				auto sinfo = &Species_info[sip->species];
				newTextColor = RGB(sinfo->fred_color.rgb.r, sinfo->fred_color.rgb.g, sinfo->fred_color.rgb.b);
			}
		}

		COLORREF oldTextColor = pDC->SetTextColor(newTextColor);
		COLORREF newBkColor = GetSysColor(COLOR_WINDOW);
		COLORREF oldBkColor = pDC->SetBkColor(newBkColor);

		if (newTextColor == newBkColor)
			newTextColor = RGB(0xC0, 0xC0, 0xC0);   // dark gray

		if (!fDisabled && ((lpDrawItemStruct->itemState & ODS_SELECTED) != 0)) {
			pDC->SetTextColor(GetSysColor(COLOR_HIGHLIGHTTEXT));
			pDC->SetBkColor(GetSysColor(COLOR_HIGHLIGHT));
		}

		if (m_cyText == 0)
			Verify(cyItem >= CalcMinimumItemHeight());

		if (sip != nullptr)
			strText = _T(sip->name);
		else if (lpDrawItemStruct->itemID == Id_select_type_jump_node)
			strText = _T("Jump Node");
		else if (lpDrawItemStruct->itemID == Id_select_type_waypoint)
			strText = _T("Waypoint");
		else
			strText = _T("Invalid index!");

		pDC->ExtTextOut(lpDrawItemStruct->rcItem.left,
			lpDrawItemStruct->rcItem.top + std::max(0, (cyItem - m_cyText) / 2),
			ETO_OPAQUE, &(lpDrawItemStruct->rcItem), strText, strText.GetLength(), NULL);

		pDC->SetTextColor(oldTextColor);
		pDC->SetBkColor(oldBkColor);
	}

	if ((lpDrawItemStruct->itemAction & ODA_FOCUS) != 0)
		pDC->DrawFocusRect(&(lpDrawItemStruct->rcItem));
}

void color_combo_box::MeasureItem(LPMEASUREITEMSTRUCT) {
	// You must override DrawItem and MeasureItem for LBS_OWNERDRAWVARIABLE
	Assert((GetStyle() & (LBS_OWNERDRAWFIXED | CBS_HASSTRINGS)) ==
		   (LBS_OWNERDRAWFIXED | CBS_HASSTRINGS));
}

int color_combo_box::GetShipClass(int item_index)
{
	if (item_index < 0 || item_index >= GetCount())
		return -1;
	return (int)GetItemData(item_index);
}

int color_combo_box::GetItemIndex(int ship_class)
{
	for (int i = 0; i < m_new_ship_type_combo_box.GetCount(); i++)
		if ((int)m_new_ship_type_combo_box.GetItemData(i) == ship_class)
			return i;
	return -1;
}

bool url_launch(const char *url)
{
	int r;

	r = (int) ShellExecute(NULL, "open", url, NULL, NULL, SW_SHOW);
	if (r < 32) {
		const char *txt = NULL;

		switch (r) {
		case 0:	txt = XSTR("The operating system is out of memory or resources.", 1107); break;
		case ERROR_BAD_FORMAT: txt = XSTR("The .EXE file is invalid (non-Win32 .EXE or error in .EXE image).", 1108); break;
		case SE_ERR_ACCESSDENIED: txt = XSTR("The operating system denied access to the specified file. ", 1109); break;
		case SE_ERR_ASSOCINCOMPLETE: txt = XSTR("The filename association is incomplete or invalid.\r\n(You need to have a default Internet browser installed)", 1110); break;
		case SE_ERR_DDEBUSY: txt = XSTR("The DDE transaction could not be completed because other DDE transactions were being processed.", 1111); break;
		case SE_ERR_DDEFAIL: txt = XSTR("The DDE transaction failed.", 1112); break;
		case SE_ERR_DDETIMEOUT: txt = XSTR("The DDE transaction could not be completed because the request timed out.", 1113); break;
		case SE_ERR_DLLNOTFOUND: txt = XSTR("The specified dynamic-link library was not found.", 1114); break;
		case SE_ERR_OOM: txt = XSTR("There was not enough memory to complete the operation.", 1115); break;
		case SE_ERR_SHARE: txt = XSTR("A sharing violation occurred.", 1116); break;

		// No browser installed message
		case SE_ERR_NOASSOC: txt = XSTR("\r\nNo web browser found.  There isn't one installed or if \r\none is installed, it isn't set to be the default browser.\r\n\r\n", 1117); break;

		case ERROR_FILE_NOT_FOUND:
		case ERROR_PATH_NOT_FOUND: txt = XSTR("\r\nUnable to locate Fred Help file: \\data\\freddocs\\index.html\r\n", 1479); break;

		default: txt = XSTR("Unknown error occurred.", 1118); break;
		}

		AfxMessageBox(txt, MB_OK | MB_ICONERROR);
		return false;
	}

	return true;
}

// ---------------------------------------------------------------------------
// MCP tool call handler — runs on the main MFC thread
// ---------------------------------------------------------------------------

// Sets Mission_filename (without extension) and returns a pointer to the
// extension within pathname (including the dot), or "" if there is none.
static const char *set_mission_filename_from_path(const char *pathname)
{
	auto sep_ch = strrchr(pathname, '\\');
	if (!sep_ch)
		sep_ch = strrchr(pathname, '/');
	auto filename = (sep_ch != nullptr) ? (sep_ch + 1) : pathname;
	auto len = strlen(filename);

	// drop extension
	auto ext_ch = strrchr(filename, '.');
	if (ext_ch != nullptr)
		len = ext_ch - filename;
	if (len >= 80)
		len = 79;
	strncpy(Mission_filename, filename, len);
	Mission_filename[len] = 0;

	return (ext_ch != nullptr) ? ext_ch : "";
}

static void mcp_handle_load_mission(McpToolRequest *req)
{
	clean_up_selections();
	auto ext = set_mission_filename_from_path(req->filepath);

	if (FREDDoc_ptr->load_mission(req->filepath)) {
		CString title;
		title.Format("%s%s", Mission_filename, ext);
		FREDDoc_ptr->autosave("nothing");
		FREDDoc_ptr->SetTitle((LPCTSTR)title);
		FREDDoc_ptr->SetModifiedFlag(FALSE);
		Undo_count = 0;
		if (Fred_view_wnd)
			Fred_view_wnd->Invalidate();
		req->success = true;
		sprintf(req->result_message,
			"Mission loaded successfully: %s", Mission_filename);
	} else {
		Mission_filename[0] = '\0';
		req->success = false;
		sprintf(req->result_message,
			"Failed to load mission: %s", req->filepath);
	}
}

static void mcp_handle_save_mission(McpToolRequest *req, MissionFormat format)
{
	auto ext = set_mission_filename_from_path(req->filepath);

	Fred_mission_save save;
	save.set_save_format(format);
	save.set_always_save_display_names(Always_save_display_names);
	save.set_view_pos(view_pos);
	save.set_view_orient(view_orient);
	save.set_fred_alt_names(Fred_alt_names);
	save.set_fred_callsigns(Fred_callsigns);

	if (save.save_mission_file(req->filepath) == 0) {
		CString title;
		title.Format("%s%s", Mission_filename, ext);
		FREDDoc_ptr->SetTitle((LPCTSTR)title);
		FREDDoc_ptr->SetModifiedFlag(FALSE);
		req->success = true;
		sprintf(req->result_message,
			"Mission saved successfully: %s", req->filepath);
	} else {
		req->success = false;
		sprintf(req->result_message,
			"Failed to save mission: %s", req->filepath);
	}
}

LRESULT CMainFrame::OnMcpToolCall(WPARAM /*wParam*/, LPARAM lParam)
{
	auto *req = reinterpret_cast<McpToolRequest*>(lParam);

	switch (req->tool) {
	case McpToolId::LOAD_MISSION:
		if (!validate_no_dialogs_open(req->result_message)) {
			req->success = false;
		} else {
			mcp_handle_load_mission(req);
		}
		break;

	case McpToolId::SAVE_MISSION:
		if (!validate_no_dialogs_open(req->result_message)) {
			req->success = false;
		} else {
			mcp_handle_save_mission(req, MissionFormat::STANDARD);
		}
		break;

	case McpToolId::NEW_MISSION:
		if (!validate_no_dialogs_open(req->result_message)) {
			req->success = false;
		} else {
			create_new_mission();
			if (Fred_view_wnd)
				Fred_view_wnd->Invalidate();
			FREDDoc_ptr->SetTitle("Untitled");
			FREDDoc_ptr->SetModifiedFlag(FALSE);
			req->success = true;
			req->result_message = "New empty mission created";
		}
		break;

	case McpToolId::LOAD_SHIP_MODEL:
		{
			// req->filepath is repurposed to hold the ship class name
			int sip_idx = ship_info_lookup(req->filepath);
			if (sip_idx < 0) {
				req->success = false;
				sprintf(req->result_message,
					"Ship class not found: %s", req->filepath);
			} else {
				int model_num = model_load(&Ship_info[sip_idx], false);
				if (model_num >= 0) {
					Ship_info[sip_idx].model_num = model_num;
					req->success = true;
					sprintf(req->result_message,
						"Model loaded for %s", req->filepath);
				} else {
					req->success = false;
					sprintf(req->result_message,
						"Failed to load model for %s", req->filepath);
				}
			}
		}
		break;

	case McpToolId::UNLOAD_SHIP_MODEL:
		{
			// req->filepath is repurposed to hold the ship class name
			int sip_idx = ship_info_lookup(req->filepath);
			if (sip_idx < 0) {
				req->success = false;
				sprintf(req->result_message,
					"Ship class not found: %s", req->filepath);
			} else if (Ship_info[sip_idx].model_num >= 0) {
				model_unload(Ship_info[sip_idx].model_num);
				req->success = true;
				sprintf(req->result_message,
					"Model unloaded for %s", req->filepath);
			} else {
				req->success = true;
				sprintf(req->result_message,
					"Model was not loaded for %s", req->filepath);
			}
		}
		break;

	case McpToolId::REBUILD_SEXP_FOREST:
		mcp_sexp_forest_rebuild();
		req->success = true;
		req->result_message = "SEXP forest rebuilt";
		break;

	case McpToolId::GET_SEXP_LISTING:
		{
			Assertion(req->input_json != nullptr, "GET_SEXP_LISTING requires input_json");
			int opf = (int)json_integer_value(json_object_get(req->input_json, "opf"));
			int parent_node = (int)json_integer_value(json_object_get(req->input_json, "parent_node"));
			int arg_index = (int)json_integer_value(json_object_get(req->input_json, "arg_index"));
			req->result_json = mcp_sexp_forest_get_listing_on_main_thread(opf, parent_node, arg_index);
			req->success = true;
		}
		break;

	case McpToolId::GET_SERVER_INFO:
		{
			json_t *info = json_object();
			json_object_set_new(info, "status", json_string("running"));
			json_object_set_new(info, "hint", json_string("Use get_mod_info for mod details, get_mission_info for mission details, and get_ui_status for UI state."));

			// Mission context (if loaded)
			if (Mission_filename[0] != '\0') {
				SCP_string full_name;
				sprintf(full_name, "%s%s", Mission_filename, FS_MISSION_FILE_EXT);
				json_object_set_new(info, "mission_filename", json_string(full_name.c_str()));
				json_object_set_new(info, "mission_title", json_string(The_mission.name));
			}

			// Mod context (if available)
			set_optional_string(info, "mod_title", Mod_title.c_str(), true);
			set_optional_string(info, "mod_version", Mod_version.c_str(), true);
			json_object_set_new(info, "supports_unicode", json_boolean(Unicode_text_mode));

			req->result_json = make_json_tool_result(info);
			req->success = true;
		}
		break;

	case McpToolId::GET_MISSION_INFO:
		{
			json_t *info = json_object();

			// Full filename with extension
			if (Mission_filename[0] != '\0') {
				SCP_string full_name;
				sprintf(full_name, "%s%s", Mission_filename, FS_MISSION_FILE_EXT);
				json_object_set_new(info, "filename", json_string(full_name.c_str()));
			} else {
				json_object_set_new(info, "filename", json_string(""));
			}

			json_object_set_new(info, "title", json_string(The_mission.name));
			json_object_set_new(info, "author", json_string(The_mission.author.c_str()));
			json_object_set_new(info, "created", json_string(The_mission.created));
			json_object_set_new(info, "modified", json_string(The_mission.modified));
			json_object_set_new(info, "notes", json_string(The_mission.notes));
			json_object_set_new(info, "mission_desc", json_string(The_mission.mission_desc));

			// Game type as human-readable string
			{
				const char *type_str = "unknown";
				int gt = The_mission.game_type;
				if (gt & MISSION_TYPE_MULTI_DOGFIGHT)
					type_str = "multiplayer dogfight";
				else if (gt & MISSION_TYPE_MULTI_TEAMS)
					type_str = "multiplayer team-versus-team";
				else if (gt & MISSION_TYPE_MULTI_COOP)
					type_str = "multiplayer co-op";
				else if (gt & MISSION_TYPE_TRAINING)
					type_str = "single-player training";
				else if (gt & MISSION_TYPE_SINGLE)
					type_str = "single-player";
				json_object_set_new(info, "game_type", json_string(type_str));
			}

			// Respawn settings
			json_object_set_new(info, "respawns", json_integer((int)The_mission.num_respawns));
			json_object_set_new(info, "max_respawn_delay", json_integer(The_mission.max_respawn_delay));

			// Mission flags
			{
				json_t *flags_obj = json_object();
				for (size_t i = 0; i < Num_parse_mission_flags; i++) {
					if (!Parse_mission_flags[i].in_use)
						continue;
					bool is_set = The_mission.flags[Parse_mission_flags[i].def];
					json_object_set_new(flags_obj, Parse_mission_flags[i].name, json_boolean(is_set));
				}
				json_object_set_new(info, "mission_flags", flags_obj);
			}
			json_object_set_new(info, "all_teams_at_war", json_boolean(Mission_all_attack != 0));

			// Support ships
			{
				json_t *support = json_object();
				json_object_set_new(support, "disallowed",
					json_boolean(The_mission.support_ships.max_support_ships == 0));
				json_object_set_new(support, "max_hull_repair",
					json_real(The_mission.support_ships.max_hull_repair_val));
				json_object_set_new(support, "max_subsys_repair",
					json_real(The_mission.support_ships.max_subsys_repair_val));
				json_object_set_new(info, "support_ships", support);
			}

			// Contrail threshold
			json_object_set_new(info, "contrail_threshold", json_integer(The_mission.contrail_threshold));

			// Command messages
			json_object_set_new(info, "command_sender", json_string(The_mission.command_sender));
			if (The_mission.command_persona >= 0 && The_mission.command_persona < (int)Personas.size())
				json_object_set_new(info, "command_persona", json_string(Personas[The_mission.command_persona].name));
			else
				json_object_set_new(info, "command_persona", json_null());

			// Loading screens
			set_optional_string(info, "loading_screen_640", The_mission.loading_screen[GR_640], true);
			set_optional_string(info, "loading_screen_1024", The_mission.loading_screen[GR_1024], true);

			// Squadron
			set_optional_string(info, "squadron_name", The_mission.squad_name, true);
			set_optional_string(info, "squadron_logo_filename", The_mission.squad_filename, true);

			// AI profile
			if (The_mission.ai_profile != nullptr)
				json_object_set_new(info, "ai_profile", json_string(The_mission.ai_profile->profile_name));
			else
				json_object_set_new(info, "ai_profile", json_null());

			// Sound environment
			{
				const sound_env &env = The_mission.sound_environment;
				if (env.id >= 0 && env.id < (int)EFX_presets.size()) {
					json_t *env_obj = json_object();
					json_object_set_new(env_obj, "preset", json_string(EFX_presets[env.id].name.c_str()));
					json_object_set_new(env_obj, "volume", json_real(env.volume));
					json_object_set_new(env_obj, "damping", json_real(env.damping));
					json_object_set_new(env_obj, "decay", json_real(env.decay));
					json_object_set_new(info, "sound_environment", env_obj);
				} else {
					json_object_set_new(info, "sound_environment", json_null());
				}
			}

			// Custom data
			if (!The_mission.custom_data.empty()) {
				json_t *data_obj = json_object();
				for (const auto &kv : The_mission.custom_data) {
					json_object_set_new(data_obj, kv.first.c_str(), json_string(kv.second.c_str()));
				}
				json_object_set_new(info, "custom_data", data_obj);
			}

			// Custom strings
			if (!The_mission.custom_strings.empty()) {
				json_t *strings_arr = json_array();
				for (const auto &cs : The_mission.custom_strings) {
					json_t *cs_obj = json_object();
					json_object_set_new(cs_obj, "name", json_string(cs.name.c_str()));
					json_object_set_new(cs_obj, "value", json_string(cs.value.c_str()));
					json_object_set_new(cs_obj, "text", json_string(cs.text.c_str()));
					json_array_append_new(strings_arr, cs_obj);
				}
				json_object_set_new(info, "custom_strings", strings_arr);
			}

			req->result_json = make_json_tool_result(info);
			req->success = true;
		}
		break;

	case McpToolId::GET_UI_STATUS:
		{
			SCP_string buf;

			// Check if a modal dialog is blocking the main window
			bool modal_active = !IsWindowEnabled();
			sprintf_concat(buf, "modal_dialog_active: %s\n", modal_active ? "true" : "false");

			if (!modal_active) {
				buf += "open_editors:";

				bool any_open = false;
				for (auto &info : g_editor_info) {
					auto wnd = info.getCWndPtr();
					if (wnd && wnd->IsWindowVisible()) {
						sprintf_concat(buf, " %s,", info.editor_name);
						any_open = true;
					}
				}

				if (!any_open) {
					sprintf_concat(buf, " none");
				} else {
					// Remove trailing comma
					if (!buf.empty() && buf.back() == ',')
						buf.pop_back();
				}
			}

			req->success = true;
			req->result_message = std::move(buf);
		}
		break;

	case McpToolId::MISSION_TOOL:
		mcp_handle_mission_tool(req->filepath, req->input_json, req);
		break;

	default:
		req->success = false;
		req->result_message = "Unknown MCP tool";
		break;
	}

	mcp_signal_completion(req);
	return 0;
}
