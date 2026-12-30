// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
// Boot-time renderer. No installed GUI server or filesystem is required.
#include "keyboard.h"
#include "os_api.h"
#include "console_glyphs.h"
#include "setup_gui.h"
#include "gui_cursors.h"
#include <string.h>

extern OsFramebuffer ConsoleFramebuffer(void);
static OsFramebuffer fb;
static int left,top,pitch,mx,my,buttons,bar,step,rowOffset;
enum { WIDTH=616, FACE=0xc0c0c0, LIGHT=0xffffff, DARK=0x404040, BLUE=0x000080 };
static struct { int x,y,w,h,key; } hits[40];
static int count,dragging;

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

static int editing;
void GuiSetupFooter(const char *keys) {
    editing=strstr(keys,"ESC =")!=NULL;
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
    if (strstr(keys,"Y = Replace")) {
        button(x,"Yes",'y');
        button(x+80,"No",'n');
    }
    if (strstr(keys,"UP/DOWN")) {
        button(x+96,"Up",'k');
        button(x+144,"Down",'j');
    }
    if (strstr(keys,"I =")) {
        button(x,"Use slot",'i');
        button(x+208,"Create",'c');
        button(x+284,"Delete",'d');
        hit(left+364,top+28+10*pitch,196,pitch,'r');

    }
    if (strstr(keys,"P =")) button(x,"Partitions",'p');
    if (strstr(keys,"SPACE = Toggle")) button(x+220,"Toggle",' ');
    if (strstr(keys,"ESC =")) button(left+530,"Cancel",27);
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
        if (step<=3 && row>=4 && row<=14)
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

// Both renderers use the same pointer and keyboard event loop for the form.
// Register hit boxes once so repainting a field never consumes another slot.
void GuiSetupForm(int graphical, int x, int y, int width, int fields) {
    editing=1;
    dragging=0;
    int spacing;
    if (graphical) {
        x=left+20;
        y=top+28+(y-1)*pitch+rowOffset;
        spacing=pitch;
        for (int i=0;i<count;i++)
            if (hits[i].key=='\n') hits[i].key=GUI_SUBMIT;
    } else {
        fb=ConsoleFramebuffer();
        count=0;
        mx=fb.width/2;
        my=fb.height/2;
        x*=8;
        y*=16;
        spacing=16;
    }
    for (int i=0;i<fields;i++)
        hit(x,y+2*i*spacing,width*8,spacing,GUI_ROW+i);
}

static int hitAtMouse(void) {
    for (int i=count-1;i>=0;i--)
        if (mx>=hits[i].x && mx<hits[i].x+hits[i].w &&
            my>=hits[i].y && my<hits[i].y+hits[i].h) return hits[i].key;
    return 0;
}

static void cursor(int show) {
    static uint32_t saved[POINTER_SIZE][POINTER_SIZE];
    static const Pointer *shape;
    if (show) {
        int key=hitAtMouse();
        shape=dragging ? &pointerDrag : key==GUI_DRAG ? &pointerGrab :
              key ? &pointerLink : &pointerArrow;
    }
    // Restore the exact shape previously drawn, even if capture changed.
    for (int y=0;y<POINTER_SIZE;y++) for (int x=0;x<POINTER_SIZE;x++) {
        unsigned shade=shape->pixels[y][x];
        int px=mx+x-shape->hotX,py=my+y-shape->hotY;
        if (!shade || (unsigned)px>=fb.width || (unsigned)py>=fb.height) continue;
        volatile uint32_t *p=fb.pixels+py*fb.stride+px;
        if (show) {
            saved[y][x]=*p;
            *p=pixel(pointerColor(shade));
        } else *p=saved[y][x];
    }
}

// The two setup types differ only in how the component list is selected.
int GuiSetupMode(void) {
    GuiSetupPage(0,"Setup Type",19,"E = Express     C = Custom     Q = Exit Setup");
    int x=left+20,y=top+45;
    fill(x,y,576,68,LIGHT);
    fill(x,y,6,68,BLUE);
    label(x+20,y+12,"Welcome to EFI64-DOS Setup",BLUE);
    label(x+20,y+37,"Choose how you want to install EFI64-DOS.",0);
    for (int i=0;i<2;i++) {
        int sy=y+85+i*78;
        box(x,sy,576,67);
        label(x+16,sy+12,i ? "Custom Setup  (C)" : "Express Setup  (E)",BLUE);
        label(x+16,sy+36,i ? "Choose individual components and optional downloads."
                              : "Install the default components from this medium.",0);
        label(x+548,sy+25,">",BLUE);
        hit(x,sy,576,67,i ? 'c' : 'e');
    }
    label(x,y+254,"Both options let you choose a disk and review partitions.",DARK);
    for (;;) {
        int c=GuiSetupKey();
        if (c=='q' || c=='Q') return 0;
        if (c=='e' || c=='E') return 'e';
        if (c=='c' || c=='C') return 'c';
    }
}

static int trackTop,travel,thumbTop,dragOffset,scrollLimit;

void GuiSetupScroll(unsigned first,unsigned total) {
    if (total<=11) return;
    int x=left+576,y=top+28+3*pitch,h=11*pitch;
    int track=h-40,thumb=track*11/total;
    scrollLimit=total-11;
    trackTop=y+20;
    travel=track-thumb;
    thumbTop=trackTop+first*travel/scrollLimit;
    fill(x,y,20,h,0xe0e0e0);
    box(x,y,20,20);
    label(x+6,y+3,"^",0);
    box(x,y+h-20,20,20);
    label(x+6,y+h-19,"v",0);
    box(x,thumbTop,20,thumb);
    hit(x,y,20,20,GUI_SCROLL+(first ? first-1 : 0));
    hit(x,y+h-20,20,20,GUI_SCROLL+first+1);
    hit(x,trackTop,20,thumbTop-trackTop,GUI_SCROLL+(first>11 ? first-11 : 0));
    hit(x,thumbTop+thumb,20,trackTop+travel-thumbTop,GUI_SCROLL+first+11);
    hit(x,thumbTop,20,thumb,GUI_DRAG);
}

int GuiSetupConfirm(int final,const char *target,const char *effect) {
    int x=left+36,y=top+100;
    GuiSetupFooter("");
    int yes=0;
    // Only the modal buttons accept clicks. Offset the second Yes button
    // so double-clicking the first one cannot accept both warnings.
    int bx=x+(final ? 226 : 330);
    for (;;) {
        count=0;
        box(x,y,544,188);
        fill(x+4,y+4,536,23,BLUE);
        label(x+12,y+8,final ? "Final warning  (2 of 2)" : "Confirm disk changes  (1 of 2)",LIGHT);
        label(x+16,y+40,target,BLUE);
        label(x+16,y+65,effect,0x800000);
        label(x+16,y+87,final ? "No warranty. Setup may erase data or break your system."
                              : "Back up your files before continuing.",0);
        label(x+16,y+111,final ? "Accept this risk and write to disk now?"
                               : "Is this the correct target?",0);
        label(x+16,y+151,"Y + Enter or N",DARK);
        for (int i=0;i<2;i++) {
            int b=i ? x+436 : bx;
            if (i==(yes ? 0 : 1)) fill(b-2,y+143,88,32,0);
            box(b,y+145,84,28);
            label(b+30,y+151,i ? "No" : "Yes",0);
            hit(b,y+145,84,28,GUI_ROW+i);
        }
        int c=GuiSetupKey();
        if (c==GUI_ROW) return 1;
        if (c==GUI_ROW+1 || c=='q' || c=='Q' || c=='n' || c=='N') return 0;
        if (c=='\n') return yes;
        if (c=='y' || c=='Y') yes=1;
        if (c=='\t') yes=!yes;
    }
}

int GuiSetupKey(void) {
    int result=0,escape=0;
    if (fb.pixels) cursor(1);
    while (!result) {
        CHAR8 ch;
        if (KbdTryGetChar(&ch)) {
            if (ch==27 && editing) {
                // Consume arrow sequences without inserting navigation keys into passwords.
                CHAR8 next;
                if (KbdTryGetChar(&next) && (next=='[' || next=='O')) {
                    int csi=next=='[';
                    while (KbdTryGetChar(&next) && next<0x40) {}
                    if (csi && next=='Z') result=GUI_BACKTAB;
                } else result=27;
            } else if (ch==27) escape=1;
            else if (escape==1 && ch=='[') escape=2;
            else if (escape==2) {
                result=ch=='A' ? 'k' : ch=='B' ? 'j' : 0;
                escape=0;
            } else result=ch=='\r' ? '\n' : ch;
        }
        INT32 dx,dy;
        if (!fb.pixels) continue;
        int state=MousePoll(&dx,&dy);
        if (dx || dy) {
            cursor(0);
            mx+=dx;
            my+=dy;
            if (mx<0) mx=0;
            if (my<0) my=0;
            if (mx>(int)fb.width-1) mx=fb.width-1;
            if (my>(int)fb.height-1) my=fb.height-1;
            cursor(1);
        }
        int wasDragging=dragging;
        if (!(state&1)) dragging=0;
        if (dragging) {
            int pos=my-dragOffset-trackTop;
            if (pos<0) pos=0;
            if (pos>travel) pos=travel;
            int first=(pos*scrollLimit+travel/2)/travel;
            if (trackTop+first*travel/scrollLimit!=thumbTop)
                result=GUI_SCROLL+first;
        } else if ((state&1) && !(buttons&1)) {
            int key=hitAtMouse();
            if (key==GUI_DRAG) {
                dragging=1;
                dragOffset=my-thumbTop;
            } else if (key) result=key;
        }
        if (wasDragging!=dragging) {
            cursor(0);
            cursor(1);
        }
        buttons=state;
        __asm__ volatile("pause");
    }
    if (result<GUI_SCROLL) dragging=0;
    if (fb.pixels) cursor(0);
    return result;
}
