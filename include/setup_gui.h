// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#pragma once
enum { DESKTOP = 1, PANEL, TITLE, FOCUS, WARNING, SHADOW, FIELD, ACCENT };
enum { GUI_ROW = 4096 };
int GuiSetupBegin(void);
void GuiSetupPage(int step,const char *title,int height,const char *keys);
void GuiSetupRow(int row,int color,const char *text);
void GuiSetupFooter(const char *keys);
void GuiSetupProgress(unsigned done,unsigned total);
enum { GUI_BACKTAB = GUI_ROW + 33, GUI_SUBMIT };
void GuiSetupForm(int graphical, int x, int y, int width, int fields);
int GuiSetupKey(void);
enum { GUI_DRAG = GUI_ROW + 32, GUI_SCROLL = GUI_ROW + 64 };
int GuiSetupMode(void);
void GuiSetupScroll(unsigned first,unsigned count);
int GuiSetupConfirm(int final,const char *target,const char *effect);
