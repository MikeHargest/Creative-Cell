#pragma once

#include <functional>
#include <string>
#include <vector>

// Creative Cell in Windows, for the current user only (HKCU, no admin):
// "Open with" for every format Creative Cell reads (the files open in the
// viewer, not into the library) and Explorer's thumbnails of them drawn by
// cc_thumbs.dll next to the exe. Windows doesn't let a program make itself
// the default: after this, Creative Cell is offered in "Open with" and the
// user ticks "Always" once.
bool registerShellIntegration(std::string& error);
void unregisterShellIntegration();
// Registered (by Settings or the installer), pointing at this exe's folder.
bool shellIntegrationRegistered();
// Set up by the installer for every user (its uninstaller removes it).
bool shellIntegrationByInstaller();
// Windows' Default apps page.
void openDefaultAppsSettings();
// Explorer's cached thumbnails of these files made again (drawn anew by the
// handler and stored over the old ones), at the sizes its views use; the
// views are told to show them again. Only these files: the rest of the
// cache stays. Takes a while: for a worker thread. `cancel`: stop early.
// Returns how many files got new ones.
int refreshExplorerThumbnails(const std::vector<std::string>& utf8Paths, const std::function<bool()>& cancel);
// Windows' Disk Cleanup (its "Thumbnails" clears Explorer's whole cache).
void openDiskCleanup();
