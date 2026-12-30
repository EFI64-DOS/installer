// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#pragma once
#include "efs.h"

typedef struct {
    char tag[48], digest[65];
    unsigned size;
} SetupRelease;

int SetupReleaseNewer(const char *current,const char *latest);
int LatestRelease(SetupRelease *release);
Efs *DownloadRelease(const SetupRelease *release, void (*progress)(unsigned,unsigned));
void CloseRelease(Efs *media);
