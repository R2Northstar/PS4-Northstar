global function PS4ConsoleMenu_Init

// The developer console with a pad. PC opens it with the ~ key; the PS4 game
// never creates it. R3 in the pause menus, Settings > Controls, the main menu
// and the lobby shows the console (NSPS4_OpenConsole, runtime_game_console.inl)
// and opens the system keyboard. A finished line runs as a console command, as
// pressing Enter in the console does on PC, and the console stays open to show
// the result. R3 again types the next command; L3 hides the console, and it
// hides itself when the menus close, since nothing in play can close it.
const int PS4_CONSOLE_COMMAND_MAX = 255

struct
{
	bool typing = false
	bool watching = false
} file

void function PS4ConsoleMenu_Init()
{
	foreach ( string name in [ "MainMenu", "LobbyMenu", "InGameMPMenu", "InGameSPMenu", "ControlsMenu" ] )
	{
		var menu = GetMenu( name )
		AddMenuFooterOption( menu, BUTTON_STICK_RIGHT, "%[STICK2|]% Console", "Console", PS4Console_Type )
		AddMenuFooterOption( menu, BUTTON_STICK_LEFT, "%[STICK1|]% Hide Console", "Hide Console", PS4Console_Hide, PS4Console_IsOpen )
	}
}

void function PS4Console_Type( var button )
{
	if ( file.typing )
		return
	if ( !NSPS4_OpenConsole() )
		return
	thread PS4Console_TypeThread()
	if ( !file.watching )
		thread PS4Console_HideOutsideMenus()
}

void function PS4Console_HideOutsideMenus()
{
	file.watching = true
	while ( NSPS4_IsConsoleOpen() )
	{
		if ( GetActiveMenu() == null && !file.typing )
			NSPS4_CloseConsole()
		WaitFrame()
	}
	file.watching = false
}

bool function PS4Console_IsOpen()
{
	return NSPS4_IsConsoleOpen()
}

void function PS4Console_Hide( var button )
{
	NSPS4_CloseConsole()
}

void function PS4Console_TypeThread()
{
	if ( !NSPS4_OpenTextInput( "Console", "", PS4_CONSOLE_COMMAND_MAX, false ) )
		return
	file.typing = true
	int state = NSPS4_UpdateTextInput()
	while ( state == 1 )
	{
		WaitFrame()
		state = NSPS4_UpdateTextInput()
	}
	file.typing = false

	if ( state != 2 )
		return
	string command = strip( NSPS4_GetTextInput() )
	if ( command == "" )
		return
	// The console echoes what is entered on PC.
	printl( "] " + command )
	ClientCommand( command )
}
