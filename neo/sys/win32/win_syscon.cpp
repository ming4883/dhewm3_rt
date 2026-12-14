/*
===========================================================================

Doom 3 GPL Source Code
Copyright (C) 1999-2011 id Software LLC, a ZeniMax Media company.

This file is part of the Doom 3 GPL Source Code ("Doom 3 Source Code").

Doom 3 Source Code is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

Doom 3 Source Code is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with Doom 3 Source Code.  If not, see <http://www.gnu.org/licenses/>.

In addition, the Doom 3 Source Code is also subject to certain additional terms. You should have received a copy of these additional terms immediately following the terms and conditions of the GNU General Public License which accompanied the Doom 3 Source Code.  If not, please request a copy in writing from id Software at the address below.

If you have questions concerning this license or the applicable additional terms, you may contact in writing id Software LLC, c/o ZeniMax Media Inc., Suite 120, Rockville, Maryland 20850 USA.

===========================================================================
*/

#include "sys/platform.h"
#include "framework/Licensee.h"
#include "framework/Common.h"
#include "framework/KeyInput.h"
#include "framework/EditField.h"
#include "framework/CmdSystem.h"
#include "idlib/CmdArgs.h"
#include "sys/win32/rc/AFEditor_resource.h"
#include "sys/win32/rc/doom_resource.h"

#include "sys/win32/win_local.h"

#include <errno.h>
#include <float.h>
#include <fcntl.h>
#include <stdio.h>
#include <direct.h>
#include <io.h>
#include <conio.h>

#define COPY_ID			1
#define QUIT_ID			2
#define CLEAR_ID		3

#define ERRORBOX_ID		10
#define ERRORTEXT_ID	11

#define EDIT_ID			100
#define INPUT_ID		101
#define SUGGEST_ID		102

#define	COMMAND_HISTORY	64

// Intellisense-style completion dropdown for the input line.
#define SUGGEST_MAX_ROWS	10
#define SUGGEST_MAX_ITEMS	64
#define SUGGEST_LINE_CHARS	96

typedef struct {
	HWND		hWnd;
	HWND		hwndBuffer;

	HWND		hwndButtonClear;
	HWND		hwndButtonCopy;
	HWND		hwndButtonQuit;

	HWND		hwndErrorBox;
	HWND		hwndErrorText;

	HBITMAP		hbmLogo;
	HBITMAP		hbmClearBitmap;

	HBRUSH		hbrEditBackground;
	HBRUSH		hbrErrorBackground;

	HFONT		hfBufferFont;
	HFONT		hfButtonFont;

	HWND		hwndInputLine;

	char		errorString[80];

	char		consoleText[512], returnedText[512];
	bool		quitOnClose;
	int			windowWidth, windowHeight;

	LONG_PTR	SysInputLineWndProc;

	idEditField	historyEditLines[COMMAND_HISTORY];

	int			nextHistoryLine;// the last line in the history buffer, not masked
	int			historyLine;	// the line being displayed from history buffer
								// will be <= nextHistoryLine

	idEditField	consoleField;

	// completion dropdown
	HWND		hwndSuggest;
	bool		suggestVisible;
	int			suggestCount;		// number of items currently in the list
	char		suggestNames[SUGGEST_MAX_ITEMS][MAX_EDIT_LINE];	// accepted value per row
	char		suggestPrefix[MAX_EDIT_LINE];					// prefix the list was built for
	char		suggestBefore[MAX_EDIT_LINE];					// input-line text before the completed token
	char		suggestAfter[MAX_EDIT_LINE];					// input-line text after the completed token

} WinConData;

static WinConData s_wcd;

static void Suggest_Hide( void );

// Builds the full input line with the chosen completion spliced into the
// completed token, preserving any prepended command and appended value.
static void Suggest_AcceptedLine( int sel, char *out, int outSize ) {
	idStr::snPrintf( out, outSize, "%s%s%s",
					 s_wcd.suggestBefore, s_wcd.suggestNames[sel], s_wcd.suggestAfter );
}

static LRESULT CALLBACK ConWndProc( HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
	static bool s_timePolarity;

	switch (uMsg) {
		case WM_ACTIVATE:
			if ( LOWORD( wParam ) != WA_INACTIVE ) {
				SetFocus( s_wcd.hwndInputLine );
			}
		break;
		case WM_CLOSE:
#ifdef ID_DEDICATED
			if ( cvarSystem->IsInitialized() ) {
#else
			if ( cvarSystem->IsInitialized() && com_skipRenderer.GetBool() ) {
#endif
				cmdSystem->BufferCommandText(CMD_EXEC_APPEND, "quit\n");
			} else if ( s_wcd.quitOnClose ) {
				PostQuitMessage( 0 );
			} else {
				Sys_ShowConsole( 0, false );
				win32.win_viewlog.SetBool( false );
			}
			return 0;
		case WM_CTLCOLORSTATIC:
			if ( ( HWND ) lParam == s_wcd.hwndBuffer ) {
				SetBkColor( ( HDC ) wParam, RGB( 0x00, 0x00, 0x80 ) );
				SetTextColor( ( HDC ) wParam, RGB( 0xff, 0xff, 0x00 ) );
				return ( LRESULT ) s_wcd.hbrEditBackground;
			} else if ( ( HWND ) lParam == s_wcd.hwndErrorBox ) {
				if ( s_timePolarity & 1 ) {
					SetBkColor( ( HDC ) wParam, RGB( 0x80, 0x80, 0x80 ) );
					SetTextColor( ( HDC ) wParam, RGB( 0xff, 0x0, 0x00 ) );
				} else {
					SetBkColor( ( HDC ) wParam, RGB( 0x80, 0x80, 0x80 ) );
					SetTextColor( ( HDC ) wParam, RGB( 0x00, 0x0, 0x00 ) );
				}
				return ( LRESULT ) s_wcd.hbrErrorBackground;
			}
			break;
		case WM_SYSCOMMAND:
			if ( wParam == SC_CLOSE ) {
				PostQuitMessage( 0 );
			}
			break;
		case WM_COMMAND:
			if ( ( HWND ) lParam == s_wcd.hwndSuggest && HIWORD( wParam ) == LBN_DBLCLK ) {
				if ( s_wcd.suggestVisible ) {
					int sel = (int) SendMessage( s_wcd.hwndSuggest, LB_GETCURSEL, 0, 0 );
					if ( sel >= 0 && sel < s_wcd.suggestCount ) {
						char accepted[MAX_EDIT_LINE];
						Suggest_AcceptedLine( sel, accepted, sizeof( accepted ) );
						SetWindowText( s_wcd.hwndInputLine, accepted );
						SendMessage( s_wcd.hwndInputLine, EM_SETSEL, strlen( accepted ), strlen( accepted ) );
					}
					Suggest_Hide();
					SetFocus( s_wcd.hwndInputLine );
				}
				break;
			}
			if ( wParam == COPY_ID ) {
				SendMessage( s_wcd.hwndBuffer, EM_SETSEL, 0, -1 );
				SendMessage( s_wcd.hwndBuffer, WM_COPY, 0, 0 );
			} else if ( wParam == QUIT_ID ) {
#ifdef ID_DEDICATED
				cmdSystem->BufferCommandText(CMD_EXEC_APPEND, "quit\n");
#else
				if ( s_wcd.quitOnClose ) {
					PostQuitMessage( 0 );
				} else {
					cmdSystem->BufferCommandText(CMD_EXEC_APPEND, "quit\n");
				}
#endif
			} else if ( wParam == CLEAR_ID ) {
				SendMessage( s_wcd.hwndBuffer, EM_SETSEL, 0, -1 );
				SendMessage( s_wcd.hwndBuffer, EM_REPLACESEL, FALSE, ( LPARAM ) "" );
				UpdateWindow( s_wcd.hwndBuffer );
			}
			break;
		case WM_CREATE:
			s_wcd.hbrEditBackground = CreateSolidBrush( RGB( 0x00, 0x00, 0x80 ) );
			s_wcd.hbrErrorBackground = CreateSolidBrush( RGB( 0x80, 0x80, 0x80 ) );
			SetTimer( hWnd, 1, 1000, NULL );
			break;
/*
		case WM_ERASEBKGND:
			HGDIOBJ oldObject;
			HDC hdcScaled;
			hdcScaled = CreateCompatibleDC( ( HDC ) wParam );
			assert( hdcScaled != 0 );
			if ( hdcScaled ) {
				oldObject = SelectObject( ( HDC ) hdcScaled, s_wcd.hbmLogo );
				assert( oldObject != 0 );
				if ( oldObject )
				{
					StretchBlt( ( HDC ) wParam, 0, 0, s_wcd.windowWidth, s_wcd.windowHeight,
						hdcScaled, 0, 0, 512, 384,
						SRCCOPY );
				}
				DeleteDC( hdcScaled );
				hdcScaled = 0;
			}
			return 1;
*/
		case WM_TIMER:
			if ( wParam == 1 ) {
				s_timePolarity = (bool)!s_timePolarity;
				if ( s_wcd.hwndErrorBox ) {
					InvalidateRect( s_wcd.hwndErrorBox, NULL, FALSE );
				}
			}
			break;
	}

	return DefWindowProc( hWnd, uMsg, wParam, lParam );
}

/*
================
WinCon completion dropdown

The engine already has prefix-based completion callbacks (cmdSystem->
CommandCompletion / cvarSystem->CommandCompletion, used by idEditField::
AutoComplete). Here we reuse those to build an intellisense-style listbox
that appears as you type, showing the cvar/command name and its registered
description. Runs on the main thread, so calling into the cvar/cmd systems
from the input line's window proc is safe.
================
*/
typedef struct {
	char	prefix[MAX_EDIT_LINE];
	char	names[SUGGEST_MAX_ITEMS][MAX_EDIT_LINE];
	char	lines[SUGGEST_MAX_ITEMS][SUGGEST_LINE_CHARS];
	int		count;
} WinConSuggest_t;

static WinConSuggest_t s_suggest;

// Commands whose first ARGUMENT is a cvar name. Prepending one of these (or a
// cvar's current "param value" such as "set rt_nrdHitDistScale 1") must not stop
// the intellisense dropdown from matching the cvar: the engine's `set` family
// all take the cvar name at argv(1), so complete that token instead of argv(0).
static bool Suggest_IsCvarCommand( const char *cmd ) {
	if ( !cmd || !cmd[0] ) {
		return false;
	}
	static const char * const cmds[] = {
		"set", "sets", "setu", "sett", "seta", "toggle", "reset"
	};
	for ( int i = 0; i < (int)( sizeof( cmds ) / sizeof( cmds[0] ) ); i++ ) {
		if ( idStr::Icmp( cmd, cmds[i] ) == 0 ) {
			return true;
		}
	}
	return false;
}

// Byte offset of the start of token `index` in `line`. Tokens are the same
// whitespace-separated words idCmdArgs::TokenizeString produces for cvar names
// and `set` commands (no quoted strings in this context). -1 if not found.
static int Suggest_TokenOffset( const char *line, int index ) {
	int arg = 0;
	const char *p = line;
	while ( *p ) {
		while ( *p == ' ' || *p == '\t' ) {
			p++;
		}
		if ( !*p ) {
			break;
		}
		if ( arg == index ) {
			return (int)( p - line );
		}
		while ( *p && *p != ' ' && *p != '\t' ) {
			p++;
		}
		arg++;
	}
	return -1;
}

static void Suggest_AddMatch( const char *s ) {
	if ( s_suggest.count >= SUGGEST_MAX_ITEMS ) {
		return;
	}
	if ( idStr::Icmpn( s, s_suggest.prefix, strlen( s_suggest.prefix ) ) != 0 ) {
		return;
	}

	const char *desc = "";
	idCVar *cvar = cvarSystem->Find( s );
	if ( cvar && cvar->GetDescription() && cvar->GetDescription()[0] ) {
		desc = cvar->GetDescription();
	} else {
		desc = cmdSystem->GetCommandDescription( s );
	}

	idStr::Copynz( s_suggest.names[s_suggest.count], s, sizeof( s_suggest.names[0] ) );
	if ( desc && desc[0] ) {
		idStr::snPrintf( s_suggest.lines[s_suggest.count], sizeof( s_suggest.lines[0] ), "%s  -  %s", s, desc );
	} else {
		idStr::snPrintf( s_suggest.lines[s_suggest.count], sizeof( s_suggest.lines[0] ), "%s", s );
	}
	s_suggest.count++;
}

static void Suggest_Hide( void ) {
	if ( !s_wcd.hwndSuggest ) {
		return;
	}
	ShowWindow( s_wcd.hwndSuggest, SW_HIDE );
	s_wcd.suggestVisible = false;
	s_wcd.suggestCount = 0;
}

static void Suggest_Show( const char *line ) {
	if ( !s_wcd.hwndSuggest || !cvarSystem->IsInitialized() ) {
		return;
	}

	idCmdArgs args;
	args.TokenizeString( line, false );

	// Normally complete the command/cvar name at argv(0). For the `set` family
	// the cvar name lives at argv(1), so complete that token instead. This makes
	// "set rt_nrd..." and "set rt_nrdHitDistScale 1" both match the cvar.
	int tokenIndex = 0;
	if ( args.Argc() >= 1 && Suggest_IsCvarCommand( args.Argv( 0 ) ) ) {
		tokenIndex = 1;
	}

	const char *prefix = args.Argv( tokenIndex );
	idStr::Copynz( s_suggest.prefix, prefix, sizeof( s_suggest.prefix ) );

	// Remember the text surrounding the token so accepting a suggestion can
	// splice in the cvar name without dropping a prepended "set" or an
	// appended value.
	const int tokenOffset = Suggest_TokenOffset( line, tokenIndex );
	s_wcd.suggestBefore[0] = '\0';
	s_wcd.suggestAfter[0] = '\0';
	if ( tokenOffset >= 0 ) {
		int n = tokenOffset;
		if ( n > MAX_EDIT_LINE - 1 ) {
			n = MAX_EDIT_LINE - 1;
		}
		idStr::Copynz( s_wcd.suggestBefore, line, n + 1 );
		s_wcd.suggestBefore[n] = '\0';
		const char *after = line + tokenOffset + strlen( prefix );
		idStr::Copynz( s_wcd.suggestAfter, after, sizeof( s_wcd.suggestAfter ) );
	}

	s_suggest.count = 0;

	if ( s_suggest.prefix[0] == '\0' ) {
		Suggest_Hide();
		return;
	}

	cmdSystem->CommandCompletion( Suggest_AddMatch );
	cvarSystem->CommandCompletion( Suggest_AddMatch );

	if ( s_suggest.count == 0 ) {
		Suggest_Hide();
		return;
	}

	SendMessage( s_wcd.hwndSuggest, WM_SETREDRAW, FALSE, 0 );
	SendMessage( s_wcd.hwndSuggest, LB_RESETCONTENT, 0, 0 );
	for ( int i = 0; i < s_suggest.count; i++ ) {
		SendMessage( s_wcd.hwndSuggest, LB_ADDSTRING, 0, ( LPARAM ) s_suggest.lines[i] );
		idStr::Copynz( s_wcd.suggestNames[i], s_suggest.names[i], sizeof( s_wcd.suggestNames[0] ) );
	}
	SendMessage( s_wcd.hwndSuggest, LB_SETCURSEL, 0, 0 );
	SendMessage( s_wcd.hwndSuggest, WM_SETREDRAW, TRUE, 0 );

	// size to at most SUGGEST_MAX_ROWS. Children are positioned in the
	// console's client coords (the input line sits at 6,400 528x20), so place
	// the list directly above it. GetWindowRect would give screen coords here.
	int rows = s_suggest.count < SUGGEST_MAX_ROWS ? s_suggest.count : SUGGEST_MAX_ROWS;
	int itemHeight = (int) SendMessage( s_wcd.hwndSuggest, LB_GETITEMHEIGHT, 0, 0 );
	int height = rows * itemHeight + 2;
	SetWindowPos( s_wcd.hwndSuggest, HWND_TOP, 6, 400 - height - 2,
				  528, height, SWP_NOACTIVATE | SWP_SHOWWINDOW );

	s_wcd.suggestVisible = true;
	s_wcd.suggestCount = s_suggest.count;
	idStr::Copynz( s_wcd.suggestPrefix, s_suggest.prefix, sizeof( s_wcd.suggestPrefix ) );
}

static void Suggest_Refresh( void ) {
	if ( !s_wcd.hwndSuggest ) {
		return;
	}
	char line[MAX_EDIT_LINE];
	GetWindowText( s_wcd.hwndInputLine, line, MAX_EDIT_LINE );
	Suggest_Show( line );
}

static void Suggest_Move( int delta ) {
	if ( !s_wcd.suggestVisible || s_wcd.suggestCount == 0 ) {
		return;
	}
	int cur = (int) SendMessage( s_wcd.hwndSuggest, LB_GETCURSEL, 0, 0 );
	if ( cur < 0 ) {
		cur = 0;
	}
	cur += delta;
	if ( cur < 0 ) {
		cur = s_wcd.suggestCount - 1;
	} else if ( cur >= s_wcd.suggestCount ) {
		cur = 0;
	}
	SendMessage( s_wcd.hwndSuggest, LB_SETCURSEL, cur, 0 );
}

// Returns true if the currently highlighted suggestion was accepted.
static bool Suggest_Accept( void ) {
	if ( !s_wcd.suggestVisible ) {
		return false;
	}
	int cur = (int) SendMessage( s_wcd.hwndSuggest, LB_GETCURSEL, 0, 0 );
	if ( cur < 0 || cur >= s_wcd.suggestCount ) {
		Suggest_Hide();
		return true;
	}
	char accepted[MAX_EDIT_LINE];
	Suggest_AcceptedLine( cur, accepted, sizeof( accepted ) );
	SetWindowText( s_wcd.hwndInputLine, accepted );
	SendMessage( s_wcd.hwndInputLine, EM_SETSEL, strlen( accepted ), strlen( accepted ) );
	GetWindowText( s_wcd.hwndInputLine, s_wcd.consoleField.GetBuffer(), MAX_EDIT_LINE );
	s_wcd.consoleField.SetCursor( strlen( s_wcd.consoleField.GetBuffer() ) );
	Suggest_Hide();
	return true;
}

LONG WINAPI InputLineWndProc( HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
	int key, cursor;
	switch ( uMsg ) {
	case WM_KILLFOCUS:
		if ( ( HWND ) wParam == s_wcd.hWnd || ( HWND ) wParam == s_wcd.hwndErrorBox || ( HWND ) wParam == s_wcd.hwndSuggest ) {
			SetFocus( hWnd );
			return 0;
		}
		Suggest_Hide();
		break;

	case WM_KEYDOWN:
		key = Win_MapKey( lParam );

		if ( s_wcd.suggestVisible ) {
			if ( ( key == K_UPARROW ) || ( key == K_KP_UPARROW ) ) {
				Suggest_Move( -1 );
				return 0;
			}
			if ( ( key == K_DOWNARROW ) || ( key == K_KP_DOWNARROW ) ) {
				Suggest_Move( 1 );
				return 0;
			}
			if ( key == K_ESCAPE ) {
				Suggest_Hide();
				return 0;
			}
		}

		// command history
		if ( ( key == K_UPARROW ) || ( key == K_KP_UPARROW ) ) {
			if ( s_wcd.nextHistoryLine - s_wcd.historyLine < COMMAND_HISTORY && s_wcd.historyLine > 0 ) {
				s_wcd.historyLine--;
			}
			s_wcd.consoleField = s_wcd.historyEditLines[ s_wcd.historyLine % COMMAND_HISTORY ];

			SetWindowText( s_wcd.hwndInputLine, s_wcd.consoleField.GetBuffer() );
			SendMessage( s_wcd.hwndInputLine, EM_SETSEL, s_wcd.consoleField.GetCursor(), s_wcd.consoleField.GetCursor() );
			return 0;
		}

		if ( ( key == K_DOWNARROW ) || ( key == K_KP_DOWNARROW ) ) {
			if ( s_wcd.historyLine == s_wcd.nextHistoryLine ) {
				return 0;
			}
			s_wcd.historyLine++;
			s_wcd.consoleField = s_wcd.historyEditLines[ s_wcd.historyLine % COMMAND_HISTORY ];

			SetWindowText( s_wcd.hwndInputLine, s_wcd.consoleField.GetBuffer() );
			SendMessage( s_wcd.hwndInputLine, EM_SETSEL, s_wcd.consoleField.GetCursor(), s_wcd.consoleField.GetCursor() );
			return 0;
		}
		break;

	case WM_CHAR:
		key = Win_MapKey( lParam );

		GetWindowText( s_wcd.hwndInputLine, s_wcd.consoleField.GetBuffer(), MAX_EDIT_LINE );
		SendMessage( s_wcd.hwndInputLine, EM_GETSEL, (WPARAM) NULL, (LPARAM) &cursor );
		s_wcd.consoleField.SetCursor( cursor );

		// enter the line
		if ( key == K_ENTER || key == K_KP_ENTER ) {
			if ( s_wcd.suggestVisible ) {
				Suggest_Accept();
				return 0;
			}
			strncat( s_wcd.consoleText, s_wcd.consoleField.GetBuffer(), sizeof( s_wcd.consoleText ) - strlen( s_wcd.consoleText ) - 5 );
			strcat( s_wcd.consoleText, "\n" );
			SetWindowText( s_wcd.hwndInputLine, "" );

			Sys_Printf( "]%s\n", s_wcd.consoleField.GetBuffer() );

			// copy line to history buffer
			s_wcd.historyEditLines[s_wcd.nextHistoryLine % COMMAND_HISTORY] = s_wcd.consoleField;
			s_wcd.nextHistoryLine++;
			s_wcd.historyLine = s_wcd.nextHistoryLine;

			s_wcd.consoleField.Clear();
			Suggest_Hide();

			return 0;
		}

		if ( key == K_ESCAPE ) {
			Suggest_Hide();
			return 0;
		}

		// command completion
		if ( key == K_TAB ) {
			if ( s_wcd.suggestVisible ) {
				Suggest_Accept();
				return 0;
			}
			s_wcd.consoleField.AutoComplete();

			SetWindowText( s_wcd.hwndInputLine, s_wcd.consoleField.GetBuffer() );
			//s_wcd.consoleField.SetWidthInChars( strlen( s_wcd.consoleField.GetBuffer() ) );
			SendMessage( s_wcd.hwndInputLine, EM_SETSEL, s_wcd.consoleField.GetCursor(), s_wcd.consoleField.GetCursor() );

			return 0;
		}

		// clear autocompletion buffer on normal key input
		if ( ( key >= K_SPACE && key <= K_BACKSPACE ) ||
			( key >= K_KP_SLASH && key <= K_KP_PLUS ) || ( key >= K_KP_STAR && key <= K_KP_EQUALS ) ) {
			s_wcd.consoleField.ClearAutoComplete();
		}
		break;
	}

	LRESULT result = CallWindowProc( (WNDPROC)s_wcd.SysInputLineWndProc, hWnd, uMsg, wParam, lParam );

	// WM_CHAR reaching here is a normal character (Enter/Tab/Escape returned
	// above). The edit control has now inserted it, so rebuild the suggestion
	// list from the updated input text.
	if ( uMsg == WM_CHAR ) {
		Suggest_Refresh();
	}
	return result;
}

/*
** Sys_CreateConsole
*/
void Sys_CreateConsole( void ) {
	HDC hDC;
	WNDCLASS wc;
	RECT rect;
	const char *DEDCLASS = WIN32_CONSOLE_CLASS;
	int nHeight;
	int swidth, sheight;
	int DEDSTYLE = WS_POPUPWINDOW | WS_CAPTION | WS_MINIMIZEBOX;
	int i;

	memset( &wc, 0, sizeof( wc ) );

	wc.style         = 0;
	wc.lpfnWndProc   = (WNDPROC) ConWndProc;
	wc.cbClsExtra    = 0;
	wc.cbWndExtra    = 0;
	wc.hInstance     = win32.hInstance;
	wc.hIcon         = LoadIcon( win32.hInstance, MAKEINTRESOURCE(IDI_ICON1));
	wc.hCursor       = LoadCursor (NULL,IDC_ARROW);
	wc.hbrBackground = (struct HBRUSH__ *)COLOR_WINDOW;
	wc.lpszMenuName  = 0;
	wc.lpszClassName = DEDCLASS;

	if ( !RegisterClass (&wc) ) {
		return;
	}

	rect.left = 0;
	rect.right = 540;
	rect.top = 0;
	rect.bottom = 450;
	AdjustWindowRect( &rect, DEDSTYLE, FALSE );

	hDC = GetDC( GetDesktopWindow() );
	swidth = GetDeviceCaps( hDC, HORZRES );
	sheight = GetDeviceCaps( hDC, VERTRES );
	ReleaseDC( GetDesktopWindow(), hDC );

	s_wcd.windowWidth = rect.right - rect.left + 1;
	s_wcd.windowHeight = rect.bottom - rect.top + 1;

	//s_wcd.hbmLogo = LoadBitmap( win32.hInstance, MAKEINTRESOURCE( IDB_BITMAP_LOGO) );

	s_wcd.hWnd = CreateWindowEx( 0,
							   DEDCLASS,
							   GAME_NAME,
							   DEDSTYLE,
							   ( swidth - 600 ) / 2, ( sheight - 450 ) / 2 , rect.right - rect.left + 1, rect.bottom - rect.top + 1,
							   NULL,
							   NULL,
							   win32.hInstance,
							   NULL );

	if ( s_wcd.hWnd == NULL ) {
		return;
	}

	//
	// create fonts
	//
	hDC = GetDC( s_wcd.hWnd );
	nHeight = -MulDiv( 8, GetDeviceCaps( hDC, LOGPIXELSY ), 72 );

	s_wcd.hfBufferFont = CreateFont( nHeight, 0, 0, 0, FW_LIGHT, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY, FF_MODERN | FIXED_PITCH, "Courier New" );

	ReleaseDC( s_wcd.hWnd, hDC );

	//
	// create the input line
	//
	s_wcd.hwndInputLine = CreateWindow( "edit", NULL, WS_CHILD | WS_VISIBLE | WS_BORDER |
												ES_LEFT | ES_AUTOHSCROLL,
												6, 400, 528, 20,
												s_wcd.hWnd,
												( HMENU ) INPUT_ID,	// child window ID
												win32.hInstance, NULL );

	//
	// create the intellisense-style completion dropdown (hidden until typing)
	//
	s_wcd.hwndSuggest = CreateWindow( "listbox", NULL, WS_CHILD | WS_BORDER | WS_VSCROLL |
												LBS_NOTIFY | LBS_HASSTRINGS,
												6, 260, 528, 140,
												s_wcd.hWnd,
												( HMENU ) SUGGEST_ID,
												win32.hInstance, NULL );
	if ( s_wcd.hwndSuggest ) {
		SendMessage( s_wcd.hwndSuggest, WM_SETFONT, ( WPARAM ) s_wcd.hfBufferFont, 0 );
	}
	s_wcd.suggestVisible = false;
	s_wcd.suggestCount = 0;
	s_wcd.suggestPrefix[0] = '\0';
	s_wcd.suggestBefore[0] = '\0';
	s_wcd.suggestAfter[0] = '\0';

	//
	// create the buttons
	//
	s_wcd.hwndButtonCopy = CreateWindow( "button", NULL, BS_PUSHBUTTON | WS_VISIBLE | WS_CHILD | BS_DEFPUSHBUTTON,
												5, 425, 72, 24,
												s_wcd.hWnd,
												( HMENU ) COPY_ID,	// child window ID
												win32.hInstance, NULL );
	SendMessage( s_wcd.hwndButtonCopy, WM_SETTEXT, 0, ( LPARAM ) "copy" );

	s_wcd.hwndButtonClear = CreateWindow( "button", NULL, BS_PUSHBUTTON | WS_VISIBLE | WS_CHILD | BS_DEFPUSHBUTTON,
												82, 425, 72, 24,
												s_wcd.hWnd,
												( HMENU ) CLEAR_ID,	// child window ID
												win32.hInstance, NULL );
	SendMessage( s_wcd.hwndButtonClear, WM_SETTEXT, 0, ( LPARAM ) "clear" );

	s_wcd.hwndButtonQuit = CreateWindow( "button", NULL, BS_PUSHBUTTON | WS_VISIBLE | WS_CHILD | BS_DEFPUSHBUTTON,
												462, 425, 72, 24,
												s_wcd.hWnd,
												( HMENU ) QUIT_ID,	// child window ID
												win32.hInstance, NULL );
	SendMessage( s_wcd.hwndButtonQuit, WM_SETTEXT, 0, ( LPARAM ) "quit" );


	//
	// create the scrollbuffer
	//
	s_wcd.hwndBuffer = CreateWindow( "edit", NULL, WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_BORDER |
												ES_LEFT | ES_MULTILINE | ES_AUTOVSCROLL | ES_READONLY,
												6, 40, 526, 354,
												s_wcd.hWnd,
												( HMENU ) EDIT_ID,	// child window ID
												win32.hInstance, NULL );
	SendMessage( s_wcd.hwndBuffer, WM_SETFONT, ( WPARAM ) s_wcd.hfBufferFont, 0 );

	s_wcd.SysInputLineWndProc = ( LONG_PTR ) SetWindowLongPtr( s_wcd.hwndInputLine, GWLP_WNDPROC, ( LONG_PTR ) InputLineWndProc );
	SendMessage( s_wcd.hwndInputLine, WM_SETFONT, ( WPARAM ) s_wcd.hfBufferFont, 0 );

// don't show it now that we have a splash screen up
	if ( win32.win_viewlog.GetBool() ) {
		ShowWindow( s_wcd.hWnd, SW_SHOWDEFAULT);
		UpdateWindow( s_wcd.hWnd );
		SetForegroundWindow( s_wcd.hWnd );
		SetFocus( s_wcd.hwndInputLine );
	}



	s_wcd.consoleField.Clear();

	for ( i = 0 ; i < COMMAND_HISTORY ; i++ ) {
		s_wcd.historyEditLines[i].Clear();
	}
}

/*
** Sys_DestroyConsole
*/
void Sys_DestroyConsole( void ) {
	if ( s_wcd.hWnd ) {
		ShowWindow( s_wcd.hWnd, SW_HIDE );
		CloseWindow( s_wcd.hWnd );
		DestroyWindow( s_wcd.hWnd );
		s_wcd.hWnd = 0;
	}
}

/*
** Sys_ShowConsole
*/
void Sys_ShowConsole( int visLevel, bool quitOnClose ) {

	s_wcd.quitOnClose = quitOnClose;

	if ( !s_wcd.hWnd ) {
		return;
	}

	switch ( visLevel ) {
		case 0:
			ShowWindow( s_wcd.hWnd, SW_HIDE );
		break;
		case 1:
			ShowWindow( s_wcd.hWnd, SW_SHOWNORMAL );
			SendMessage( s_wcd.hwndBuffer, EM_LINESCROLL, 0, 0xffff );
		break;
		case 2:
			ShowWindow( s_wcd.hWnd, SW_MINIMIZE );
		break;
		default:
			Sys_Error( "Invalid visLevel %d sent to Sys_ShowConsole\n", visLevel );
		break;
	}
}

/*
** Sys_ConsoleInput
*/
char *Sys_ConsoleInput( void ) {

	if ( s_wcd.consoleText[0] == 0 ) {
		return NULL;
	}

	strcpy( s_wcd.returnedText, s_wcd.consoleText );
	s_wcd.consoleText[0] = 0;

	return s_wcd.returnedText;
}

/*
** Conbuf_AppendText
*/
void Conbuf_AppendText( const char *pMsg )
{
#define CONSOLE_BUFFER_SIZE		16384

	char buffer[CONSOLE_BUFFER_SIZE*2];
	char *b = buffer;
	const char *msg;
	int bufLen;
	int i = 0;
	static unsigned long s_totalChars;

	//
	// if the message is REALLY long, use just the last portion of it
	//
	if ( strlen( pMsg ) > CONSOLE_BUFFER_SIZE - 1 )	{
		msg = pMsg + strlen( pMsg ) - CONSOLE_BUFFER_SIZE + 1;
	} else {
		msg = pMsg;
	}

	//
	// copy into an intermediate buffer
	//
	while ( msg[i] && ( ( b - buffer ) < sizeof( buffer ) - 1 ) ) {
		if ( msg[i] == '\n' && msg[i+1] == '\r' ) {
			b[0] = '\r';
			b[1] = '\n';
			b += 2;
			i++;
		} else if ( msg[i] == '\r' ) {
			b[0] = '\r';
			b[1] = '\n';
			b += 2;
		} else if ( msg[i] == '\n' ) {
			b[0] = '\r';
			b[1] = '\n';
			b += 2;
		} else if ( idStr::IsColor( &msg[i] ) ) {
			i++;
		} else {
			*b= msg[i];
			b++;
		}
		i++;
	}
	*b = 0;
	bufLen = b - buffer;

	s_totalChars += bufLen;

	//
	// replace selection instead of appending if we're overflowing
	//
	if ( s_totalChars > 0x7000 ) {
		SendMessage( s_wcd.hwndBuffer, EM_SETSEL, 0, -1 );
		s_totalChars = bufLen;
	}

	//
	// put this text into the windows console
	//
	SendMessage( s_wcd.hwndBuffer, EM_LINESCROLL, 0, 0xffff );
	SendMessage( s_wcd.hwndBuffer, EM_SCROLLCARET, 0, 0 );
	SendMessage( s_wcd.hwndBuffer, EM_REPLACESEL, 0, (LPARAM) buffer );
}

/*
** Win_SetErrorText
*/
void Win_SetErrorText( const char *buf ) {
	idStr::Copynz( s_wcd.errorString, buf, sizeof( s_wcd.errorString ) );
	if ( !s_wcd.hwndErrorBox ) {
		s_wcd.hwndErrorBox = CreateWindow( "static", NULL, WS_CHILD | WS_VISIBLE | SS_SUNKEN,
													6, 5, 526, 30,
													s_wcd.hWnd,
													( HMENU ) ERRORBOX_ID,	// child window ID
													win32.hInstance, NULL );
		SendMessage( s_wcd.hwndErrorBox, WM_SETFONT, ( WPARAM ) s_wcd.hfBufferFont, 0 );
		SetWindowText( s_wcd.hwndErrorBox, s_wcd.errorString );

		DestroyWindow( s_wcd.hwndInputLine );
		s_wcd.hwndInputLine = NULL;
	}
}
