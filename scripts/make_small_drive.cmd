@echo off
rem Make a small NTFS drive (a 256 MB virtual disk, S:) for the tests that fill a disk up.
rem Run it in an elevated prompt. The drive goes away at reboot; run this again to attach it again.
rem The tests look for the drive in the MP_TEST_SMALL_DRIVE environment variable (set here for new
rem processes with setx) and are skipped without it.
setlocal
set VHD=%SystemDrive%\work\mp-small.vhd
set SCRIPT=%TEMP%\mp-small-drive.txt
if exist S:\ (
    echo S: is already there.
    goto :setenv
)
if exist "%VHD%" (
    > "%SCRIPT%" echo select vdisk file="%VHD%"
    >> "%SCRIPT%" echo attach vdisk
) else (
    if not exist "%SystemDrive%\work" mkdir "%SystemDrive%\work"
    > "%SCRIPT%" echo create vdisk file="%VHD%" maximum=256 type=fixed
    >> "%SCRIPT%" echo attach vdisk
    >> "%SCRIPT%" echo create partition primary
    >> "%SCRIPT%" echo format fs=ntfs quick label=mpsmall
    >> "%SCRIPT%" echo assign letter=S
)
diskpart /s "%SCRIPT%"
del "%SCRIPT%"
if not exist S:\ (
    echo Could not make S:.
    exit /b 1
)
:setenv
setx MP_TEST_SMALL_DRIVE S:\ >nul
echo done: S:\ is ready, MP_TEST_SMALL_DRIVE is set for new processes.
