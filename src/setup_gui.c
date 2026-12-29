// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
// Boot-time renderer. No installed GUI server or filesystem is required.
#include "keyboard.h"
#include "os_api.h"
#include "console_glyphs.h"
#include "setup_gui.h"
#include <string.h>

extern OsFramebuffer ConsoleFramebuffer(void);
static OsFramebuffer fb;
static int left,top,pitch,mx,my,buttons,bar,step,rowOffset;
enum { WIDTH=616, FACE=0xc0c0c0, LIGHT=0xffffff, DARK=0x404040, BLUE=0x000080 };
static struct { int x,y,w,h,key; } hits[40];
static int count;

static unsigned pixel(unsigned rgb) {
    if (!fb.redFirst) return rgb;
    return ((rgb&255)<<16)|(rgb&0xff00)|(rgb>>16);
}

static void fill(int x,int y,int w,int h,unsigned color) {
    if (x<0 || y<0 || x+w>(int)fb.width || y+h>(int)fb.height) return;
    unsigned c=pixel(color);
    for (int j=0;j<h;j++) {
        volatile uint32_t *row=fb.pixels+(y+j)*fb.stride+x;
        for (int i=0;i<w;i++) row[i]=c;
    }
}

static void label(int x,int y,const char *s,unsigned color) {
    for (;*s && x+8<=(int)fb.width;s++,x+=8) {
        unsigned c=(unsigned char)*s;
        if (c<32 || c>126) continue;
        const UINT8 *glyph=font8x16_basic[c-32];
        for (int j=0;j<16;j++)
            for (int i=0;i<8;i++)
                if (glyph[j]&(128>>i)) fill(x+i,y+j,1,1,color);
    }
}

static void box(int x,int y,int w,int h) {
    fill(x,y,w,h,DARK);
    fill(x,y,w-2,h-2,LIGHT);
    fill(x+2,y+2,w-4,h-4,FACE);
}

static void hit(int x,int y,int w,int h,int key) {
    if (count<40) hits[count++]=(typeof(hits[0])){x,y,w,h,key};
}

static void button(int x,const char *name,int key) {
    int w=8*strlen(name)+20;
    box(x,bar,w,26);
    label(x+10,bar+5,name,0);
    hit(x,bar,w,26,key);
}

int GuiSetupBegin(void) {
    fb=ConsoleFramebuffer();
    if (!fb.pixels || fb.width<640 || fb.height<480) return 0;
    mx=fb.width/2;
    my=fb.height/2;
    left=(fb.width-WIDTH)/2;
    pitch=fb.height>=560 ? 22 : 18;
    fill(0,0,fb.width,fb.height,0x008080);
    return 1;
}

void GuiSetupFooter(const char *keys) {
    count=0;
    fill(left+4,bar-22,WIDTH-8,52,FACE);
    label(left+6,bar-21,keys,DARK);
    int x=left+12;
    if (strstr(keys,"BACKSPACE")) {
        button(x,"Accept",'\n');
        button(x+80,"Erase",8);
    } else if (strstr(keys,"Restart")) button(x,"Restart",'r');
    else if (strstr(keys,"any key")) button(x,"OK",'\n');
    else if (strstr(keys,"ENTER")) button(x,"Continue",'\n');
    if (strstr(keys,"UP/DOWN")) {
        button(x+96,"Up",'k');
        button(x+144,"Down",'j');
    }
    if (strstr(keys,"I =")) {
        button(x,"Use slot",'i');
        button(x+208,"Create",'c');
        button(x+284,"Delete",'d');

    }
    if (strstr(keys,"P =")) button(x,"Partitions",'p');
    if (strstr(keys,"SPACE = Toggle")) button(x+220,"Toggle",' ');
    if (strstr(keys,"Q =")) button(left+530,"Cancel",'q');
}

void GuiSetupPage(int phase,const char *title,int height,const char *keys) {
    step=phase;
    rowOffset=(19-height)*pitch/2;
    top=(fb.height-19*pitch-68)/2;
    bar=top+19*pitch+30;
    int h=bar-top+34;
    box(left,top,WIDTH,h);
    fill(left+4,top+4,WIDTH-8,23,BLUE);
    label(left+12,top+8,"EFI64-DOS Setup",LIGHT);
    label(left+164,top+8,title,LIGHT);
    static const char *steps[]={"1 Disk","2 Partitions","3 Files","4 Review","5 Install"};
    if (fb.height>=560) {
        fill(left,top-40,WIDTH,34,0x006060);
        for (int i=0;i<5;i++) {
            if (i+1==step) fill(left+123*i,top-40,123,34,BLUE);
            label(left+123*i+10,top-31,steps[i],LIGHT);
        }
    }

    GuiSetupFooter(keys);
}

void GuiSetupRow(int row,int color,const char *text) {
    int x=left+20,y=top+28+(row-1)*pitch+(row==18 ? 0 : rowOffset);
    if (step==2 && row==12) {
        if (*text=='W') button(left+372,"Entire disk",'w');
        else {
            button(left+372,"Prev",'p');
            button(left+436,"Next",'n');
        }
    }
    if (!step && row==15 && *text=='N') button(left+144,"Next",'n');
    unsigned bg=color==FOCUS ? BLUE : color==FIELD ? LIGHT : color==WARNING ? 0xffe0bc : FACE;
    unsigned fg=color==FOCUS ? LIGHT : color==WARNING ? 0x800000 : color==TITLE ? BLUE : 0;
    fill(x,y,576,pitch,bg);
    label(x,y+(pitch-16)/2,text,fg);
    if (color==FIELD || color==FOCUS) {
        if ((step==1 || step==2 || step==3) && row>=4 && row<=14)
            hit(x,y,576,pitch,GUI_ROW+row);
        if (!step && text[0]==' ' && text[1] && strchr("UAR",text[1]))
            hit(x,y,576,pitch,text[1]+32);

    }
}

void GuiSetupProgress(unsigned done,unsigned total) {
    int y=top+28+rowOffset+7*pitch;
    fill(left+20,y,576,16,LIGHT);
    fill(left+21,y+1,574ull*done/total,14,BLUE);
}

static void cursor(int show) {
    static uint32_t saved[16][12];
    for (int y=0;y<16;y++) for (int x=0;x<12;x++) {
        if (x>y || (y>10 && x!=y-5 && x!=y-6)) continue;
        volatile uint32_t *p=fb.pixels+(my+y)*fb.stride+mx+x;
        if (show) {
            saved[y][x]=*p;
            *p=(!x || x==y || y==10) ? 0 : LIGHT;
        } else *p=saved[y][x];
    }
}

int GuiSetupKey(void) {
    int result=0,escape=0;
    cursor(1);
    while (!result) {
        CHAR8 ch;
        if (KbdTryGetChar(&ch)) {
            if (ch==27) escape=1;
            else if (escape==1 && ch=='[') escape=2;
            else if (escape==2) {
                result=ch=='A' ? 'k' : ch=='B' ? 'j' : 0;
                escape=0;
            } else result=ch=='\r' ? '\n' : ch;
        }
        INT32 dx,dy;
        int state=MousePoll(&dx,&dy);
        if (dx || dy) {
            cursor(0);
            mx+=dx;
            my+=dy;
            if (mx<0) mx=0;
            if (my<0) my=0;
            if (mx>(int)fb.width-12) mx=fb.width-12;
            if (my>(int)fb.height-16) my=fb.height-16;
            cursor(1);
        }
        if ((state&1) && !(buttons&1))
            for (int i=count-1;i>=0;i--)
                if (mx>=hits[i].x && mx<hits[i].x+hits[i].w &&
                    my>=hits[i].y && my<hits[i].y+hits[i].h) {
                    result=hits[i].key;
                    break;
                }
        buttons=state;
        __asm__ volatile("pause");
    }
    cursor(0);
    return result;
}
