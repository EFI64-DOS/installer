#pragma once

#ifdef EDOS_DIRECT_BOOT
#define InstallerActive 0
#else
extern int InstallerActive;
void RunInstaller(int uefi, int graphical);
void RunSetup(void);
#endif
