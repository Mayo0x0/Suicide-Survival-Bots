@echo off
setlocal EnableDelayedExpansion
rem ============================================================================
rem  build_release.bat
rem  Packs a runtime-bundle ZIP for the SS Bots GitHub release.
rem
rem  All paths are relative to this script — it's fully portable. Just clone
rem  the repo anywhere and run this file. No game install needed.
rem
rem  Inputs (must all exist in the repo before running):
rem    .\README.md
rem    .\README.de.md
rem    .\LICENSE
rem    .\ss_bots_mm\ss_bots_mm.vdf
rem    .\cfg\ss_bots_mm.cfg
rem    .\waypoints\*.txt
rem    .\ss_bots_mm\build\ss_bots_mm\ss_bots_mm.dll  (built by ambuild)
rem    .\sourcemod_plugins\scripting\*.sp
rem    .\sourcemod_plugins\translations\*.txt, .\sourcemod_plugins\gamedata\*.txt
rem    .\sourcemod_plugins\plugins\*.smx              (built by spcomp)
rem
rem  Output:
rem    .\ss_bots_v<VERSION>\        (folder with the release tree)
rem    .\ss_bots_v<VERSION>.zip     (ZIP for GitHub release upload)
rem ============================================================================

rem ---- CONFIG ----------------------------------------------------------------
set "REL_VER=2.8.0"
rem ----------------------------------------------------------------------------

rem %~dp0 is "this script's directory" with trailing backslash. Use it as the
rem root for every relative path; everything stays portable.
set "REPO=%~dp0"
if "%REPO:~-1%"=="\" set "REPO=%REPO:~0,-1%"

set "REL_NAME=ss_bots_v%REL_VER%"
set "OUT_DIR=%REPO%\%REL_NAME%"
set "OUT_ZIP=%REPO%\%REL_NAME%.zip"

echo.
echo ============================================================
echo  SS Bots release bundler v%REL_VER%
echo ============================================================
echo   Repo    : %REPO%
echo   Out dir : %OUT_DIR%
echo   Out ZIP : %OUT_ZIP%
echo ============================================================
echo.

rem ---- Source paths (all relative to repo) -----------------------------------
set "MM_DLL=%REPO%\ss_bots_mm\build\ss_bots_mm\ss_bots_mm.dll"
set "VDF=%REPO%\ss_bots_mm\ss_bots_mm.vdf"
set "CFG=%REPO%\cfg\ss_bots_mm.cfg"
set "SP_DIR=%REPO%\sourcemod_plugins\scripting"
set "SMX_DIR=%REPO%\sourcemod_plugins\plugins"

rem ---- Sanity check sources --------------------------------------------------
rem NOTE: we use explicit "if errorlevel 1" instead of "||" because some
rem paths the user might encounter contain parens (e.g. "(1)..."), and
rem cmd's parser gets confused trying to back-match parens across "||".
set "MISSING="
call :check "%REPO%\README.md"                "README.md"
if errorlevel 1 set "MISSING=1"
call :check "%REPO%\README.de.md"             "README.de.md"
if errorlevel 1 set "MISSING=1"
call :check "%REPO%\LICENSE"                  "LICENSE"
if errorlevel 1 set "MISSING=1"
call :check "%MM_DLL%"                        "ss_bots_mm.dll - run ambuild?"
if errorlevel 1 set "MISSING=1"
call :check "%VDF%"                           "ss_bots_mm.vdf"
if errorlevel 1 set "MISSING=1"
call :check "%CFG%"                           "ss_bots_mm.cfg"
if errorlevel 1 set "MISSING=1"
call :check "%SP_DIR%\ss_flagfix.sp"          "ss_flagfix.sp"
if errorlevel 1 set "MISSING=1"
call :check "%SP_DIR%\ss_botpush.sp"          "ss_botpush.sp"
if errorlevel 1 set "MISSING=1"
call :check "%SP_DIR%\ss_botmenu.sp"          "ss_botmenu.sp"
if errorlevel 1 set "MISSING=1"
call :check "%SMX_DIR%\ss_botmenu.smx"        "ss_botmenu.smx - run spcomp?"
if errorlevel 1 set "MISSING=1"
call :check "%REPO%\sourcemod_plugins\translations\ss_botmenu.phrases.txt" "ss_botmenu.phrases.txt"
if errorlevel 1 set "MISSING=1"
call :check "%REPO%\sourcemod_plugins\gamedata\suicidesurvival.txt" "gamedata suicidesurvival.txt"
if errorlevel 1 set "MISSING=1"
call :check "%SP_DIR%\ss_propobserve.sp"      "ss_propobserve.sp"
if errorlevel 1 set "MISSING=1"
call :check "%SMX_DIR%\ss_flagfix.smx"        "ss_flagfix.smx - run spcomp?"
if errorlevel 1 set "MISSING=1"
call :check "%SMX_DIR%\ss_botpush.smx"        "ss_botpush.smx - run spcomp?"
if errorlevel 1 set "MISSING=1"
call :check "%SMX_DIR%\ss_propobserve.smx"    "ss_propobserve.smx - run spcomp?"
if errorlevel 1 set "MISSING=1"

if defined MISSING (
    echo.
    echo *** ABORT: one or more source files are missing. Build them first,
    echo     then re-run this script.
    echo.
    pause
    exit /b 1
)

rem ---- Clean previous output -------------------------------------------------
if exist "%OUT_DIR%" (
    echo Removing previous output directory...
    rmdir /S /Q "%OUT_DIR%"
)
if exist "%OUT_ZIP%" del /Q "%OUT_ZIP%"

rem ---- Create directory tree -------------------------------------------------
echo Creating directory tree...
mkdir "%OUT_DIR%"                                          >NUL 2>&1
mkdir "%OUT_DIR%\addons"                                   >NUL 2>&1
mkdir "%OUT_DIR%\cfg"                                      >NUL 2>&1
mkdir "%OUT_DIR%\addons\metamod"                           >NUL 2>&1
mkdir "%OUT_DIR%\addons\ss_bots_mm\waypoints"              >NUL 2>&1
mkdir "%OUT_DIR%\addons\sourcemod"                         >NUL 2>&1
mkdir "%OUT_DIR%\addons\sourcemod\scripting"               >NUL 2>&1
mkdir "%OUT_DIR%\addons\sourcemod\plugins"                 >NUL 2>&1
mkdir "%OUT_DIR%\addons\sourcemod\translations"            >NUL 2>&1
mkdir "%OUT_DIR%\addons\sourcemod\gamedata\core.games\custom" >NUL 2>&1

rem ---- Copy top-level docs ---------------------------------------------------
echo Copying README + LICENSE...
copy /Y "%REPO%\README.md"     "%OUT_DIR%\README.md"     >NUL
copy /Y "%REPO%\README.de.md"  "%OUT_DIR%\README.de.md"  >NUL
copy /Y "%REPO%\LICENSE"       "%OUT_DIR%\LICENSE"       >NUL

rem ---- Copy MM plugin --------------------------------------------------------
echo Copying MM plugin DLL + VDF...
copy /Y "%MM_DLL%" "%OUT_DIR%\addons\ss_bots_mm.dll"           >NUL
copy /Y "%VDF%"    "%OUT_DIR%\addons\metamod\ss_bots_mm.vdf"   >NUL
copy /Y "%CFG%"    "%OUT_DIR%\cfg\ss_bots_mm.cfg"              >NUL
copy /Y "%REPO%\waypoints\*.txt" "%OUT_DIR%\addons\ss_bots_mm\waypoints\" >NUL

rem ---- Copy SP plugin sources + compiled -------------------------------------
echo Copying SourceMod plugins ^(sources + compiled^)...
copy /Y "%SP_DIR%\ss_flagfix.sp"      "%OUT_DIR%\addons\sourcemod\scripting\"  >NUL
copy /Y "%SP_DIR%\ss_botpush.sp"      "%OUT_DIR%\addons\sourcemod\scripting\"  >NUL
copy /Y "%SP_DIR%\ss_botmenu.sp"      "%OUT_DIR%\addons\sourcemod\scripting\"  >NUL
copy /Y "%SP_DIR%\ss_propobserve.sp"  "%OUT_DIR%\addons\sourcemod\scripting\"  >NUL
copy /Y "%SMX_DIR%\ss_flagfix.smx"    "%OUT_DIR%\addons\sourcemod\plugins\"    >NUL
copy /Y "%SMX_DIR%\ss_botpush.smx"    "%OUT_DIR%\addons\sourcemod\plugins\"    >NUL
copy /Y "%SMX_DIR%\ss_botmenu.smx"    "%OUT_DIR%\addons\sourcemod\plugins\"    >NUL
copy /Y "%REPO%\sourcemod_plugins\translations\*.txt" "%OUT_DIR%\addons\sourcemod\translations\" >NUL
copy /Y "%REPO%\sourcemod_plugins\gamedata\*.txt" "%OUT_DIR%\addons\sourcemod\gamedata\core.games\custom\" >NUL
copy /Y "%SMX_DIR%\ss_propobserve.smx" "%OUT_DIR%\addons\sourcemod\plugins\"   >NUL

rem ---- Write a tiny INSTALL.txt inside the bundle ----------------------------
echo Writing INSTALL.txt...
> "%OUT_DIR%\INSTALL.txt" echo SS Bots v%REL_VER% - Quick Install
>>"%OUT_DIR%\INSTALL.txt" echo ===========================================
>>"%OUT_DIR%\INSTALL.txt" echo.
>>"%OUT_DIR%\INSTALL.txt" echo 1. Install Metamod:Source 1.11 ^(stable, Windows 32-bit^)
>>"%OUT_DIR%\INSTALL.txt" echo    Download: https://www.metamodsource.net/downloads.php?branch=stable
>>"%OUT_DIR%\INSTALL.txt" echo    Extract into your SuicideSurvival folder
>>"%OUT_DIR%\INSTALL.txt" echo    so you get ^<mod^>/SuicideSurvival/addons/metamod/.
>>"%OUT_DIR%\INSTALL.txt" echo.
>>"%OUT_DIR%\INSTALL.txt" echo 2. Install SourceMod 1.11 ^(stable, Windows 32-bit^)
>>"%OUT_DIR%\INSTALL.txt" echo    Download: https://www.sourcemod.net/downloads.php?branch=stable
>>"%OUT_DIR%\INSTALL.txt" echo    Extract into the same SuicideSurvival folder.
>>"%OUT_DIR%\INSTALL.txt" echo.
>>"%OUT_DIR%\INSTALL.txt" echo 3. Extract the 'addons' and 'cfg' folders from this archive
>>"%OUT_DIR%\INSTALL.txt" echo    into ^<mod^>/SuicideSurvival/, overwriting if asked.
>>"%OUT_DIR%\INSTALL.txt" echo.
>>"%OUT_DIR%\INSTALL.txt" echo 4. Launch the game, load a map, open the console ^(~^),
>>"%OUT_DIR%\INSTALL.txt" echo    type:  ss_bot_help
>>"%OUT_DIR%\INSTALL.txt" echo    Bot menu on a key:  bind b ss_bot_menu
>>"%OUT_DIR%\INSTALL.txt" echo    If the menu stays invisible, add the menu fonts: see README, "Bot menu".
>>"%OUT_DIR%\INSTALL.txt" echo.
>>"%OUT_DIR%\INSTALL.txt" echo Full docs: README.md ^(English^) / README.de.md ^(Deutsch^)

rem ---- Create the ZIP via Windows tar (forward-slash entry paths) -----------
echo Creating ZIP...
"%SystemRoot%\System32\tar.exe" -a -c -f "%OUT_ZIP%" -C "%OUT_DIR%" *
if errorlevel 1 (
    echo *** ZIP creation failed. Output folder is at "%OUT_DIR%".
    pause
    exit /b 1
)

rem ---- Report ----------------------------------------------------------------
echo.
echo ============================================================
echo  Done.
echo ============================================================
echo   ZIP     : %OUT_ZIP%
echo   Folder  : %OUT_DIR%
for %%F in ("%OUT_ZIP%") do echo   Size    : %%~zF bytes
echo ============================================================
echo.
echo Upload "%REL_NAME%.zip" as the release asset on GitHub.
echo.
pause
exit /b 0


rem ---- Helper: check that a source file exists -------------------------------
:check
if exist "%~1" (
    echo   [ ok ] %~2
    exit /b 0
) else (
    echo   [MISS] %~2
    echo          ^(expected at: %~1^)
    exit /b 1
)
