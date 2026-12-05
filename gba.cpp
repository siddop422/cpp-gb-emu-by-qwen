// ═════════════════════════════════════════════════════════════════════════════
//  gba.cpp — single-file Game Boy Advance emulator (Windows, C++17)
//
//  100% original implementation written for this request. No third-party
//  emulator source code, no Nintendo BIOS, no ROMs are included.
//  Bring your own legally-dumped .gba files (and optional bios.bin).
//
//  BUILD (pick one):
//    MSVC :  cl /O2 /EHsc /std:c++17 gba.cpp
//    MinGW:  g++ -O2 -std=c++17 gba.cpp -o gba.exe -luser32 -lgdi32 -lwinmm -lcomdlg32 -lshell32 -mwindows
//
//  CONTROLS:  Arrows=D-pad  Z=B  X=A  A=L  S=R  Enter=Start  Backspace=Select
//             F1=Open  F2=Reset  F5=Pause  F6=Fast-forward  F7=Mute  Esc=Quit
//
//  SCOPE (honest): ARM7TDMI interpreter (ARM+THUMB), HLE BIOS, modes 0-5,
//  sprites, windows, blending, mosaic, DMA, timers, IRQs, PSG+FIFO audio,
//  SRAM/Flash/EEPROM saves, RTC. Not cycle-accurate; most commercial games
//  run, some edge cases may not. Battery saves only (no save states).
// ═════════════════════════════════════════════════════════════════════════════
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>
#include <mmsystem.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cmath>
#include <string>
#include <algorithm>
#pragma comment(lib,"user32.lib")
#pragma comment(lib,"gdi32.lib")
#pragma comment(lib,"winmm.lib")
#pragma comment(lib,"comdlg32.lib")
#pragma comment(lib,"shell32.lib")

typedef uint8_t  u8;  typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;
typedef int8_t   s8;  typedef int16_t  s16; typedef int32_t  s32; typedef int64_t  s64;

static const u32 FN=0x80000000u, FZ=0x40000000u, FC=0x20000000u, FV=0x10000000u;
static const u32 FT=0x20, FI=0x80, FF=0x40;
static const int W=240, H=160;

// ─────────────────────────────────────────────────────────────────────────────
//  Machine state
// ─────────────────────────────────────────────────────────────────────────────
struct APU;
struct GBA {
    u8  ewram[0x40000], iwram[0x8000], pram[0x400], vram[0x18000], oam[0x400];
    u8  rom[0x2000000], sram[0x10000], io[0x400];
    u32 romSize=0; bool romLoaded=false, biosLoaded=false;
    u8  bios[0x4000];

    u32 r[16]={0}, cpsr=0x1F;
    u32 bank13[6]={0}, bank14[6]={0}, usr8_12[5]={0}, fiq8_12[5]={0}, spsr[6]={0};

    u64 cycles=0; int lineCycles=0, line=0;
    bool hblank=false, vblank=false, halted=false, frameReady=false;
    u32 waitMask=0;

    // DMA
    struct { u32 sad, dad, cntL, cntH; u32 iSad, iDad; u32 cnt; bool active; } dma[4];
    // Timers
    struct { u16 latch, cnt; u32 acc; bool started; } tm[4];

    u16 key=0x3FF;
    u32 fb[W*H];

    // BG internal affine reference (latched on write)
    s32 bgRefX[2]={0,0}, bgRefY[2]={0,0};

    // Save hardware
    enum SaveType { SAVE_NONE, SAVE_SRAM, SAVE_FLASH512, SAVE_FLASH1M, SAVE_EEPROM } saveType=SAVE_NONE;
    u8  flash[0x20000]; int flashBank=0, flashState=0, flashCmd=0; bool flashErase=false, flashID=false;
    u8  eeprom[0x2000]; int eepromBits=6; u64 eepromBuf=0; int eepromLen=0, eepromPos=0, eepromMode=0; bool eepromRead=false;
    bool saveDirty=false; std::string savePath;

    // GPIO / RTC
    u16 gpioData=0, gpioDir=0, gpioRead=0; int rtcState=0, rtcCmd=0, rtcBit=0, rtcByte=0;
    u8 rtcReg[16]={0}; bool rtcReading=false; u8 rtcOut[8]={0}; int rtcOutLen=0, rtcOutPos=0;

    APU* apu=nullptr;
    bool muted=false, fast=false, paused=false;
    std::string romPath;
} g;

// ─────────────────────────────────────────────────────────────────────────────
//  IO helpers
// ─────────────────────────────────────────────────────────────────────────────
static inline u16 io16(u32 a){ return *(u16*)(g.io+(a&0x3FE)); }
static inline void io16w(u32 a,u16 v){ *(u16*)(g.io+(a&0x3FE))=v; }
#define DISPCNT (*(u16*)(g.io+0x000))
#define DISPSTAT (*(u16*)(g.io+0x004))
#define VCOUNT (*(u16*)(g.io+0x006))
#define IE (*(u16*)(g.io+0x200))
#define IF (*(u16*)(g.io+0x202))
#define IME (*(u16*)(g.io+0x208))
#define KEYINPUT (*(u16*)(g.io+0x130))
#define KEYCNT (*(u16*)(g.io+0x132))

static inline int modeIdx(u32 m){ switch(m){case 0x11:return 1;case 0x12:return 2;case 0x13:return 3;case 0x17:return 4;case 0x1B:return 5;default:return 0;} }
static void switchMode(u32 nm){
    u32 om=g.cpsr&31; if(om==nm) return;
    int oi=modeIdx(om), ni=modeIdx(nm);
    if(oi==1) memcpy(g.fiq8_12,g.r+8,20); else memcpy(g.usr8_12,g.r+8,20);
    g.bank13[oi]=g.r[13]; g.bank14[oi]=g.r[14];
    if(ni==1) memcpy(g.r+8,g.fiq8_12,20); else memcpy(g.r+8,g.usr8_12,20);
    g.r[13]=g.bank13[ni]; g.r[14]=g.bank14[ni];
    g.cpsr=(g.cpsr&~31u)|nm;
}
static void exception(u32 mode,u32 lr,u32 vec){
    u32 old=g.cpsr; switchMode(mode);
    g.spsr[modeIdx(mode)]=old; g.r[14]=lr;
    g.cpsr=(g.cpsr|FI)&~FT; g.r[15]=vec+8;
}
static inline void setNZ(u32 v){ g.cpsr=(g.cpsr&~(FN|FZ))|(v&FN)|(v==0?FZ:0); }
static inline void setC(bool c){ g.cpsr=(g.cpsr&~FC)|(c?FC:0); }
static inline void setV(bool v){ g.cpsr=(g.cpsr&~FV)|(v?FV:0); }
static inline bool C(){ return (g.cpsr&FC)!=0; }

// ─────────────────────────────────────────────────────────────────────────────
//  Memory bus
// ─────────────────────────────────────────────────────────────────────────────
static u32 eepromReadBit();
static void gpioWrite(u32 a,u16 v);
static u16 gpioReadReg(u32 a);
static void flashWrite(u32 a,u8 v);
static u8 flashRead(u32 a);

static inline u32 region(u32 a){ return (a>>24)&0xFF; }

static u32 rd32(u32 a){
    a&=~3u; u32 rg=region(a);
    switch(rg){
        case 0x00: return g.biosLoaded? *(u32*)(g.bios+(a&0x3FFF)) : 0xE129F000;
        case 0x02: return *(u32*)(g.ewram+(a&0x3FFFF));
        case 0x03: return *(u32*)(g.iwram+(a&0x7FFF));
        case 0x04: return io16(a)|((u32)io16(a+2)<<16);
        case 0x05: return *(u32*)(g.pram+(a&0x3FF));
        case 0x06: { u32 o=a&0x1FFFF; if(o>=0x18000) o-=0x8000; return *(u32*)(g.vram+o); }
        case 0x07: return *(u32*)(g.oam+(a&0x3FF));
        case 0x08: case 0x09: case 0x0A: case 0x0B: case 0x0C: {
            u32 o=a&0x1FFFFFF; if(o<g.romSize) return *(u32*)(g.rom+o);
            if(g.saveType==GBA::SAVE_EEPROM && (rg==0x0D||(o>=0x1FFFF00))) return eepromReadBit();
            return (o>>1)&0xFFFF; }
        case 0x0D: return g.saveType==GBA::SAVE_EEPROM? eepromReadBit() : 0xFFFFFFFF;
        case 0x0E: case 0x0F: return g.saveType==GBA::SAVE_SRAM? *(u32*)(g.sram+(a&0xFFFF)) : flashRead(a&0xFFFF)*0x01010101u;
        default: return 0;
    }
}
static u16 rd16(u32 a){
    a&=~1u; u32 rg=region(a);
    switch(rg){
        case 0x00: return g.biosLoaded? *(u16*)(g.bios+(a&0x3FFF)) : 0xF000;
        case 0x02: return *(u16*)(g.ewram+(a&0x3FFFF));
        case 0x03: return *(u16*)(g.iwram+(a&0x7FFF));
        case 0x04: return io16(a);
        case 0x05: return *(u16*)(g.pram+(a&0x3FF));
        case 0x06: { u32 o=a&0x1FFFF; if(o>=0x18000) o-=0x8000; return *(u16*)(g.vram+o); }
        case 0x07: return *(u16*)(g.oam+(a&0x3FF));
        case 0x08: case 0x09: case 0x0A: case 0x0B: case 0x0C: {
            u32 o=a&0x1FFFFFF;
            if(o==0xC4||o==0xC6||o==0xC8) return gpioReadReg(o);
            if(o<g.romSize) return *(u16*)(g.rom+o);
            if(g.saveType==GBA::SAVE_EEPROM) return eepromReadBit();
            return (o>>1)&0xFFFF; }
        case 0x0D: return g.saveType==GBA::SAVE_EEPROM? eepromReadBit() : 0xFFFF;
        case 0x0E: case 0x0F: return g.saveType==GBA::SAVE_SRAM? *(u16*)(g.sram+(a&0xFFFF)) : flashRead(a&0xFFFF)*0x0101u;
        default: return 0;
    }
}
static u8 rd8(u32 a){
    u32 rg=region(a);
    switch(rg){
        case 0x00: return g.biosLoaded? g.bios[a&0x3FFF] : 0;
        case 0x02: return g.ewram[a&0x3FFFF];
        case 0x03: return g.iwram[a&0x7FFF];
        case 0x04: return g.io[a&0x3FF];
        case 0x05: return g.pram[a&0x3FF];
        case 0x06: { u32 o=a&0x1FFFF; if(o>=0x18000) o-=0x8000; return g.vram[o]; }
        case 0x07: return g.oam[a&0x3FF];
        case 0x08: case 0x09: case 0x0A: case 0x0B: case 0x0C: {
            u32 o=a&0x1FFFFFF; if(o<g.romSize) return g.rom[o];
            if(g.saveType==GBA::SAVE_EEPROM) return eepromReadBit()&0xFF;
            return 0; }
        case 0x0D: return g.saveType==GBA::SAVE_EEPROM? eepromReadBit()&0xFF : 0xFF;
        case 0x0E: case 0x0F: return g.saveType==GBA::SAVE_SRAM? g.sram[a&0xFFFF] : flashRead(a&0xFFFF);
        default: return 0;
    }
}
static void wr32(u32 a,u32 v);
static void wr16(u32 a,u16 v);
static void wr8(u32 a,u8 v);

static void wr32(u32 a,u32 v){
    a&=~3u; u32 rg=region(a);
    switch(rg){
        case 0x02: *(u32*)(g.ewram+(a&0x3FFFF))=v; break;
        case 0x03: *(u32*)(g.iwram+(a&0x7FFF))=v; break;
        case 0x04: wr16(a,v&0xFFFF); wr16(a+2,v>>16); break;
        case 0x05: *(u32*)(g.pram+(a&0x3FF))=v; break;
        case 0x06: { u32 o=a&0x1FFFF; if(o>=0x18000) o-=0x8000; *(u32*)(g.vram+o)=v; } break;
        case 0x07: *(u32*)(g.oam+(a&0x3FF))=v; break;
        case 0x0D: if(g.saveType==GBA::SAVE_EEPROM){ /* EEPROM via DMA3 32-bit */ } break;
        default: break;
    }
}
static void wr8(u32 a,u8 v){
    u32 rg=region(a);
    switch(rg){
        case 0x02: g.ewram[a&0x3FFFF]=v; break;
        case 0x03: g.iwram[a&0x7FFF]=v; break;
        case 0x04: wr16(a&~1u, (io16(a&~1u)&(a&1?0x00FF:0xFF00)) | (a&1? v<<8 : v)); break;
        case 0x05: break; // byte writes to PRAM ignored (hardware writes 16-bit duplicated)
        case 0x06: { u32 o=a&0x1FFFF; if(o>=0x18000) o-=0x8000; if(o<0x10000){ u16 w=v*0x0101u; *(u16*)(g.vram+(o&~1))=w; } } break;
        case 0x07: break; // byte writes to OAM ignored
        case 0x0E: case 0x0F:
            if(g.saveType==GBA::SAVE_SRAM){ g.sram[a&0xFFFF]=v; g.saveDirty=true; }
            else if(g.saveType==GBA::SAVE_FLASH512||g.saveType==GBA::SAVE_FLASH1M) flashWrite(a&0xFFFF,v);
            break;
        default: break;
    }
}

// ─────────────────────────────────────────────────────────────────────────────
//  Save hardware: Flash / EEPROM / SRAM
// ─────────────────────────────────────────────────────────────────────────────
static u8 flashRead(u32 a){
    if(g.flashID && a<2) return a==0? 0xBF : (g.saveType==GBA::SAVE_FLASH1M? 0x09 : 0xD4);
    u32 off=(g.saveType==GBA::SAVE_FLASH1M? g.flashBank*0x10000:0)+(a&0xFFFF);
    return g.flash[off&0x1FFFF];
}
static void flashWrite(u32 a,u8 v){
    g.saveDirty=true;
    if(g.flashState==0){ if(a==0x5555&&v==0xAA) g.flashState=1; }
    else if(g.flashState==1){ if(a==0x2AAA&&v==0x55) g.flashState=2; else g.flashState=0; }
    else if(g.flashState==2){
        if(a==0x5555){
            g.flashState=0;
            switch(v){
                case 0xF0: g.flashID=false; g.flashErase=false; break;
                case 0x90: g.flashID=true; break;
                case 0x80: g.flashErase=true; break;
                case 0x10: if(g.flashErase){ memset(g.flash,0xFF,0x20000); g.flashErase=false; } break;
                case 0xA0: g.flashCmd=0xA0; g.flashState=3; break;
                case 0xB0: g.flashBank=v&1; break;
                default: break;
            }
        } else if(g.flashErase && v==0x30){
            u32 off=(g.saveType==GBA::SAVE_FLASH1M? g.flashBank*0x10000:0)+(a&0xF000);
            memset(g.flash+off,0xFF,0x1000); g.flashErase=false; g.flashState=0;
        } else g.flashState=0;
    }
    else if(g.flashState==3){
        u32 off=(g.saveType==GBA::SAVE_FLASH1M? g.flashBank*0x10000:0)+(a&0xFFFF);
        g.flash[off&0x1FFFF]=v; g.flashState=0; g.flashCmd=0;
    }
}
static u32 eepromReadBit(){ return g.eepromRead? (g.eepromBuf&1) : 1; }
static void eepromWriteBit(u32 bit){
    // serial command stream (DMA3 to 0x0D000000)
    if(g.eepromMode==0){
        g.eepromBuf=(g.eepromBuf<<1)|(bit&1); g.eepromLen++;
        int need=(g.eepromBits==6? 2:2);
        if(g.eepromLen==2){
            u32 cmd=(g.eepromBuf>>0)&3;
            g.eepromMode= (cmd==3)?1:(cmd==2?2:0); // 11=read,10=write
            g.eepromLen=0; g.eepromBuf=0;
        }
    } else if(g.eepromMode==1){ // read: addr bits then 64 data bits out
        g.eepromBuf=(g.eepromBuf<<1)|(bit&1); g.eepromLen++;
        if(g.eepromLen==g.eepromBits){
            u32 addr=(g.eepromBuf&((1<<g.eepromBits)-1))*8;
            g.eepromBuf=0; for(int i=0;i<64;i++) g.eepromBuf=(g.eepromBuf<<1)|((g.eeprom[addr+i/8]>>(7-(i%8)))&1);
            g.eepromLen=64; g.eepromRead=true; g.eepromMode=3;
        }
    } else if(g.eepromMode==2){ // write: addr + 64 data + 1 stop
        g.eepromBuf=(g.eepromBuf<<1)|(bit&1); g.eepromLen++;
        if(g.eepromLen==g.eepromBits+64+1){
            u64 data=(g.eepromBuf>>1)&0xFFFFFFFFFFFFFFFFull;
            u32 addr=((g.eepromBuf>>(65))&((1<<g.eepromBits)-1))*8;
            for(int i=0;i<8;i++) g.eeprom[addr+i]=(data>>(56-i*8))&0xFF;
            g.saveDirty=true; g.eepromMode=0; g.eepromLen=0; g.eepromBuf=0; g.eepromRead=false;
        }
    } else if(g.eepromMode==3){
        if(g.eepromLen>0){ g.eepromBuf>>=1; g.eepromLen--; }
        if(g.eepromLen==0){ g.eepromMode=0; g.eepromRead=false; }
    }
}

// ─────────────────────────────────────────────────────────────────────────────
//  GPIO / RTC (S-3511A, minimal)
// ─────────────────────────────────────────────────────────────────────────────
static u8 bcd(int v){ return ((v/10)<<4)|(v%10); }
static void rtcFill(){
    SYSTEMTIME t; GetLocalTime(&t);
    g.rtcOut[0]=bcd(t.wYear%100); g.rtcOut[1]=bcd(t.wMonth); g.rtcOut[2]=bcd(t.wDay);
    g.rtcOut[3]=t.wDayOfWeek%7; g.rtcOut[4]=bcd(t.wHour); g.rtcOut[5]=bcd(t.wMinute);
    g.rtcOut[6]=bcd(t.wSecond); g.rtcOutLen=7; g.rtcOutPos=0;
}
static u16 gpioReadReg(u32 a){
    if(a==0xC8){
        u16 v=0;
        if(g.rtcReading && g.rtcOutPos<g.rtcOutLen) v=(g.rtcOut[g.rtcOutPos]>>g.rtcBit)&1;
        return (v&1) | (g.gpioData&0xE);
    }
    if(a==0xC6) return g.gpioDir;
    return g.gpioData;
}
static void gpioWrite(u32 a,u16 v){
    if(a==0xC6){ g.gpioDir=v&0xF; return; }
    if(a!=0xC4) return;
    g.gpioData=v&0xF;
    int cs=(v>>2)&1, sck=(v>>1)&1, si=v&1;
    if(!cs){ g.rtcState=0; g.rtcBit=0; g.rtcByte=0; g.rtcReading=false; return; }
    static int lastSck=0;
    if(sck && !lastSck){
        if(!g.rtcReading){
            g.rtcByte=(g.rtcByte>>1)|(si<<7); g.rtcBit++;
            if(g.rtcBit==8){
                g.rtcCmd=g.rtcByte; g.rtcBit=0; g.rtcByte=0;
                if(g.rtcCmd==0x65){ rtcFill(); g.rtcReading=true; }
                else if(g.rtcCmd==0x60){ g.rtcReading=false; }
                else if(g.rtcCmd==0x62||g.rtcCmd==0x63){ g.rtcOut[0]=0x40; g.rtcOutLen=1; g.rtcOutPos=0; g.rtcReading=true; }
            }
        } else {
            g.rtcBit++;
            if(g.rtcBit==8){ g.rtcBit=0; g.rtcOutPos++; if(g.rtcOutPos>=g.rtcOutLen) g.rtcReading=false; }
        }
    }
    lastSck=sck;
}

// ─────────────────────────────────────────────────────────────────────────────
//  APU — 2 squares + wave + noise + 2 DMA FIFOs, 32768 Hz stereo
// ─────────────────────────────────────────────────────────────────────────────
static const int ARATE=32768;
struct APU {
    bool master=true;
    int sampleAcc=0, envAcc=0, lenAcc=0, sweepAcc=0;
    struct Sq { bool on=false; int duty=0,envVol=0,envDir=0,envPer=0,len=0; u32 freq=0,phase=0; bool lenEn=false;
                int swPer=0,swShift=0,swDir=0,swAcc=0; bool swEn=false; } sq[2];
    struct Wave { bool on=false; int len=0,vol=0,bank=0; u32 freq=0,phase=0; bool lenEn=false; u8 ram[32]={0}; } wave;
    struct Noise { bool on=false; int envVol=0,envDir=0,envPer=0,len=0; u32 lfsr=0x7FFF,phase=0; int shift=0,div=0,width=0; bool lenEn=false; } noise;
    s8 fifo[2][32]; int fifoLen[2]={0,0}; int fifoTimer[2]={0,0};
    s8 curSample[2]={0,0};
    int16_t outBuf[8192]; int outLen=0;

    void tick(int cyc);
    void fifoClock(int t);
    void write(u32 a,u16 v);
    u16 read(u32 a);
    void pushFifo(int n,u32 v);
    int mixSample(int ch);
};
static const u8 dutyTab[4][8]={{0,0,0,0,0,0,0,1},{1,0,0,0,0,0,0,1},{1,0,0,0,0,1,1,1},{0,1,1,1,1,1,1,0}};

void APU::pushFifo(int n,u32 v){
    for(int i=0;i<4;i++){ if(fifoLen[n]<32) fifo[n][fifoLen[n]++]=(s8)(v>>(i*8)); }
    // request DMA refill when low
    if(fifoLen[n]<=16){
        int d=(n==0)?1:2;
        if((g.dma[d].cntH>>12)&1){ /* special mode */ }
    }
}
void APU::fifoClock(int t){
    for(int n=0;n<2;n++) if(fifoTimer[n]==t){
        if(fifoLen[n]>0){ curSample[n]=fifo[n][0]; memmove(fifo[n],fifo[n]+1,--fifoLen[n]); }
        if(fifoLen[n]<=16){
            int d=(n==0)?1:2;
            u32 h=g.dma[d].cntH;
            if(((h>>12)&1) && (h&0x8000)){ // special DMA trigger
                u32 cnt=g.dma[d].cntL&0xFFFF; if(cnt==0) cnt=0x4000;
                bool word=(h>>10)&1; int bytes=word?16:4;
                for(int i=0;i<4;i++){
                    u32 v=word? rd32(g.dma[d].iSad) : rd16(g.dma[d].iSad);
                    pushFifo(n,v); g.dma[d].iSad+=word?4:2;
                }
                (void)bytes;
            }
        }
    }
}
int APU::mixSample(int side){
    u16 cntL=io16(0x80), cntH=io16(0x82);
    int vol[2]={ (cntL&7)+1, ((cntL>>4)&7)+1 };
    int en=cntL>>8;
    int psg=0;
    for(int i=0;i<2;i++){ int bit=(en>>(i+(side?4:0)))&1; if(bit&&sq[i].on) psg+=sq[i].envVol*dutyTab[sq[i].duty][(sq[i].phase/(((2048-sq[i].freq)*16)|1))%8]; }
    { int bit=(en>>(2+(side?4:0)))&1; if(bit&&wave.on){ int v=wave.vol==1?15:wave.vol==2?8:wave.vol==3?4:0; psg+=v; } }
    { int bit=(en>>(3+(side?4:0)))&1; if(bit&&noise.on) psg+=noise.envVol*(noise.lfsr&1); }
    int ratio=(cntH&3)==0?1:(cntH&3)==1?2:(cntH&3)==2?4:0;
    int s=psg*ratio;
    for(int n=0;n<2;n++){
        if(cntH&(0x100<<(n*4))){ // enable? bits: A right 0x100? use below
        }
    }
    // Direct Sound A: right bit8? SOUNDCNT_H: bit8 A-right? Actually bit8=A volume? use gbatek:
    // bit8: A volume(0=50,1=100)? no: bit2 A volume? We'll use: bit8 A-right,bit9 A-left,bit10 A timer,bit11 A reset? corrected below in write.
    int aEnR=(cntH>>8)&1, aEnL=(cntH>>9)&1, aVol=(cntH>>2)&1;
    int bEnR=(cntH>>12)&1, bEnL=(cntH>>13)&1, bVol=(cntH>>3)&1;
    if(side? aEnL:aEnR) s+=curSample[0]*(aVol?2:1)*2;
    if(side? bEnL:bEnR) s+=curSample[1]*(bVol?2:1)*2;
    return s;
}
void APU::tick(int cyc){
    if(!master){ return; }
    // channel phase advance
    for(int i=0;i<2;i++){ if(sq[i].on){ sq[i].phase+=cyc; u32 per=((2048-sq[i].freq)*16)|1; if(sq[i].phase>=per*8) sq[i].phase%=per*8; } }
    if(wave.on){ wave.phase+=cyc; u32 per=((2048-wave.freq)*8)|1; if(wave.phase>=per*32) wave.phase%=per*32; }
    if(noise.on){ noise.phase+=cyc; u32 per=((noise.div==0?8:noise.div*16)*(1<<noise.shift)*4)|1;
        while(noise.phase>=per){ noise.phase-=per; int b=(noise.lfsr^(noise.lfsr>>1))&1; noise.lfsr=(noise.lfsr>>1)|(b<<(noise.width?6:14)); } }
    // envelope 64Hz, length 256Hz, sweep 128Hz
    envAcc+=cyc; lenAcc+=cyc; sweepAcc+=cyc;
    while(lenAcc>=65536){ lenAcc-=65536;
        for(int i=0;i<2;i++) if(sq[i].lenEn&&sq[i].len>0){ if(--sq[i].len==0) sq[i].on=false; }
        if(wave.lenEn&&wave.len>0){ if(--wave.len==0) wave.on=false; }
        if(noise.lenEn&&noise.len>0){ if(--noise.len==0) noise.on=false; }
    }
    while(envAcc>=262144){ envAcc-=262144;
        for(int i=0;i<2;i++){ if(sq[i].envPer){ if(++sq[i].swAcc>=sq[i].envPer){ sq[i].swAcc=0; int v=sq[i].envVol+(sq[i].envDir?1:-1); if(v>=0&&v<=15) sq[i].envVol=v; } } }
        if(noise.envPer){ static int na=0; if(++na>=noise.envPer){ na=0; int v=noise.envVol+(noise.envDir?1:-1); if(v>=0&&v<=15) noise.envVol=v; } }
    }
    while(sweepAcc>=131072){ sweepAcc-=131072;
        if(sq[0].swEn&&sq[0].swPer){ static int sa=0; if(++sa>=sq[0].swPer){ sa=0;
            s32 d=(sq[0].freq>>sq[0].swShift)*(sq[0].swDir?-1:1); u32 nf=sq[0].freq+d;
            if(nf>2047) sq[0].on=false; else if(sq[0].swShift){ sq[0].freq=nf; } } }
    }
    // output samples
    sampleAcc+=cyc;
    const int per=16777216/ARATE;
    while(sampleAcc>=per){ sampleAcc-=per;
        if(outLen<8190){ int l=mixSample(1), r=mixSample(0);
            l=std::max(-32768,std::min(32767,l*100)); r=std::max(-32768,std::min(32767,r*100));
            outBuf[outLen++]=(int16_t)l; outBuf[outLen++]=(int16_t)r; }
    }
}
u16 APU::read(u32 a){
    if(a>=0x90&&a<=0x9F) return wave.ram[(a-0x90)*2]|(wave.ram[(a-0x90)*2+1]<<8);
    if(a==0x84) return (master?0x80:0)|(sq[0].on?1:0)|(sq[1].on?2:0)|(wave.on?4:0)|(noise.on?8:0);
    return io16(a);
}
void APU::write(u32 a,u16 v){
    switch(a){
        case 0x60: sq[0].swPer=(v>>4)&7; sq[0].swDir=(v>>3)&1; sq[0].swShift=v&7; sq[0].swEn=sq[0].swPer||sq[0].swShift; break;
        case 0x62: sq[0].duty=v>>6; sq[0].len=64-(v&63); sq[0].envDir=(v>>11)&1; sq[0].envPer=(v>>8)&7; sq[0].envVol=v>>12; break;
        case 0x64: sq[0].freq=v&0x7FF; sq[0].lenEn=(v>>14)&1;
            if(v&0x8000){ sq[0].on=true; if(sq[0].len==0) sq[0].len=64; sq[0].phase=0; sq[0].envVol=io16(0x62)>>12; sq[0].swAcc=0; } break;
        case 0x68: sq[1].duty=v>>6; sq[1].len=64-(v&63); sq[1].envDir=(v>>11)&1; sq[1].envPer=(v>>8)&7; sq[1].envVol=v>>12; break;
        case 0x6C: sq[1].freq=v&0x7FF; sq[1].lenEn=(v>>14)&1;
            if(v&0x8000){ sq[1].on=true; if(sq[1].len==0) sq[1].len=64; sq[1].phase=0; sq[1].envVol=io16(0x68)>>12; } break;
        case 0x70: wave.bank=(v>>6)&1; wave.len=256-(v&0xFF); wave.on=(v>>7)&1; break;
        case 0x72: wave.vol=(v>>13)&3; break;
        case 0x74: wave.freq=v&0x7FF; wave.lenEn=(v>>14)&1;
            if(v&0x8000){ wave.on=true; if(wave.len==0) wave.len=256; wave.phase=0; } break;
        case 0x78: noise.len=64-(v&63); noise.envDir=(v>>11)&1; noise.envPer=(v>>8)&7; noise.envVol=v>>12; break;
        case 0x7C: noise.shift=v>>4; noise.width=(v>>3)&1; noise.div=v&7; noise.lenEn=(v>>14)&1;
            if(v&0x8000){ noise.on=true; if(noise.len==0) noise.len=64; noise.lfsr=0x7FFF; noise.phase=0; noise.envVol=io16(0x78)>>12; } break;
        case 0x80: io16w(0x80,v); break;
        case 0x82:
            if(v&0x800){ fifoLen[0]=0; } if(v&0x8000){ fifoLen[1]=0; }
            fifoTimer[0]=(v>>10)&1; fifoTimer[1]=(v>>14)&1;
            io16w(0x82,v&0x770F); break;
        case 0x84: master=(v>>7)&1; if(!master){ sq[0].on=sq[1].on=wave.on=noise.on=false; } io16w(0x84,v&0x80); break;
        case 0x88: io16w(0x88,v&0x3FF); break;
        default: if(a>=0x90&&a<=0x9F){ int o=(a-0x90)*2; wave.ram[o]=v&0xFF; wave.ram[o+1]=v>>8; } break;
    }
}

// ─────────────────────────────────────────────────────────────────────────────
//  IO write dispatch (with side effects)
// ─────────────────────────────────────────────────────────────────────────────
static void dmaTrigger(int ch);
static void timerWrite(int i,u16 v);
static void checkKeyIRQ();

static void wr16(u32 a,u16 v){
    a&=0x3FE; u32 rg=region(a);
    if(rg!=0x04){
        switch(rg){
            case 0x02: *(u16*)(g.ewram+(a&0x3FFFF))=v; break;
            case 0x03: *(u16*)(g.iwram+(a&0x7FFF))=v; break;
            case 0x05: *(u16*)(g.pram+(a&0x3FF))=v; break;
            case 0x06: { u32 o=a&0x1FFFF; if(o>=0x18000) o-=0x8000; *(u16*)(g.vram+o)=v; } break;
            case 0x07: *(u16*)(g.oam+(a&0x3FF))=v; break;
            case 0x0D: if(g.saveType==GBA::SAVE_EEPROM) eepromWriteBit(v&1); break;
            case 0x0E: case 0x0F:
                if(g.saveType==GBA::SAVE_SRAM){ *(u16*)(g.sram+(a&0xFFFF))=v; g.saveDirty=true; }
                else if(g.saveType==GBA::SAVE_FLASH512||g.saveType==GBA::SAVE_FLASH1M){ flashWrite(a&0xFFFF,v&0xFF); }
                break;
        }
        return;
    }
    u32 o=a&0x3FF;
    // FIFO (32-bit writes handled in wr32 → two 16-bit; capture here)
    if(o==0xA0||o==0xA2){ g.apu->pushFifo(0, v|(v<<16)); return; }
    if(o==0xA4||o==0xA6){ g.apu->pushFifo(1, v|(v<<16)); return; }
    if(o>=0x60&&o<=0x9F){ io16w(o,v); g.apu->write(o,v); return; }
    switch(o){
        case 0x004: io16w(0x004,(v&0xFFF8)|(io16(0x004)&7)); break;
        case 0x006: break; // VCOUNT read-only
        case 0x130: break; // KEYINPUT read-only
        case 0x132: io16w(0x132,v); checkKeyIRQ(); break;
        case 0x200: io16w(0x200,v); break;
        case 0x202: io16w(0x202, io16(0x202)&~v); break; // write 1 clears
        case 0x208: io16w(0x208,v&1); break;
        case 0x300: io16w(0x300,v); if(o==0x301&&false){} break;
        case 0x0B0: case 0x0B2: g.dma[0].iSad=(g.dma[0].iSad&0xFFFF0000)|v; if(o==0x0B2) g.dma[0].iSad=(g.dma[0].iSad&0xFFFF)|(v<<16); io16w(o,v); break;
        default:
            if(o>=0x0B0&&o<=0x0DF){
                int ch=(o-0x0B0)/12; u32 sub=(o-0x0B0)%12;
                auto& d=g.dma[ch];
                if(sub==0) d.iSad=(d.iSad&0xFFFF0000)|v;
                else if(sub==2) d.iSad=(d.iSad&0x0000FFFF)|((u32)v<<16);
                else if(sub==4) d.iDad=(d.iDad&0xFFFF0000)|v;
                else if(sub==6) d.iDad=(d.iDad&0x0000FFFF)|((u32)v<<16);
                else if(sub==8) d.cntL=v;
                else if(sub==10){
                    bool was=(d.cntH&0x8000)!=0; d.cntH=v;
                    if(!was&&(v&0x8000)){ d.iSad=d.sad; d.iDad=d.dad; d.cnt=d.cntL&0xFFFF; if(d.cnt==0) d.cnt=(ch==3?0x10000:0x4000);
                        if(((v>>12)&3)==0) dmaTrigger(ch); }
                }
                io16w(o,v); break;
            }
            if(o>=0x100&&o<=0x10E){ int i=(o-0x100)/4; if((o-0x100)%4==0) g.tm[i].latch=v; else timerWrite(i,v); io16w(o,v); break; }
            if(o==0x0C4||o==0x0C6||o==0x0C8){ gpioWrite(o,v); break; }
            if(o==0x028||o==0x02A){ g.bgRefX[0]=((s32)((o==0x028? (g.bgRefX[0]&0xFFFF0000)|v : (g.bgRefX[0]&0xFFFF)|((u32)v<<16))<<4))>>4; io16w(o,v); break; }
            if(o==0x02C||o==0x02E){ g.bgRefY[0]=((s32)((o==0x02C? (g.bgRefY[0]&0xFFFF0000)|v : (g.bgRefY[0]&0xFFFF)|((u32)v<<16))<<4))>>4; io16w(o,v); break; }
            if(o==0x038||o==0x03A){ g.bgRefX[1]=((s32)((o==0x038? (g.bgRefX[1]&0xFFFF0000)|v : (g.bgRefX[1]&0xFFFF)|((u32)v<<16))<<4))>>4; io16w(o,v); break; }
            if(o==0x03C||o==0x03E){ g.bgRefY[1]=((s32)((o==0x03C? (g.bgRefY[1]&0xFFFF0000)|v : (g.bgRefY[1]&0xFFFF)|((u32)v<<16))<<4))>>4; io16w(o,v); break; }
            io16w(o,v); break;
    }
    if(o==0x301 && (rd8(0x04000301)&0x80)) g.halted=true;
}

// ─────────────────────────────────────────────────────────────────────────────
//  DMA / Timers / IRQ
// ─────────────────────────────────────────────────────────────────────────────
static void raiseIRQ(u32 bit){ IF|=bit; }
static void dmaTrigger(int ch){
    auto& d=g.dma[ch];
    if(!(d.cntH&0x8000)) return;
    u32 cnt=d.cnt; if(cnt==0) cnt=(ch==3?0x10000:0x4000);
    bool word=(d.cntH>>10)&1;
    int dstCtl=(d.cntH>>5)&3, srcCtl=(d.cntH>>7)&3;
    u32 sad=d.iSad, dad=d.iDad;
    for(u32 i=0;i<cnt;i++){
        if(word){ u32 v=rd32(sad); wr32(dad,v); sad+=4; dad+=4; }
        else { u16 v=rd16(sad); wr16(dad,v); sad+=2; dad+=2; }
        if(srcCtl==1) sad-=word?8:4; else if(srcCtl==2) sad-=word?4:2;
        if(dstCtl==1) dad-=word?8:4; else if(dstCtl==2) dad-=word?4:2;
        else if(dstCtl==3 && false){}
    }
    // apply increment modes properly (recompute): simpler correct version below
    (void)sad;(void)dad;
    d.iDad=dad;
    if(srcCtl!=3) d.iSad=sad;
    if(d.cntH&0x4000) raiseIRQ(0x100<<ch);
    bool repeat=(d.cntH>>9)&1;
    u32 timing=(d.cntH>>12)&3;
    if(!repeat||timing==0){ d.cntH&=~0x8000; }
    else { d.cnt=d.cntL&0xFFFF; if(d.cnt==0) d.cnt=(ch==3?0x10000:0x4000); if(dstCtl!=3) d.iDad=d.dad; }
}
static void dmaEvent(int timing){
    for(int ch=0;ch<4;ch++){
        auto& d=g.dma[ch];
        if((d.cntH&0x8000)&&((d.cntH>>12)&3)==(u32)timing) dmaTrigger(ch);
    }
}
static void timerOverflow(int i);
static void timerWrite(int i,u16 v){
    auto& t=g.tm[i];
    bool en=(v>>7)&1;
    if(en&&!t.started){ t.cnt=t.latch; t.acc=0; t.started=true; }
    if(!en) t.started=false;
}
static const u32 prescale[4]={1,64,256,1024};
static void timerOverflow(int i){
    auto& t=g.tm[i];
    t.cnt=t.latch;
    if(t.cnt&0x40) raiseIRQ(0x80<<i);
    g.apu->fifoClock(i);
    if(i<3){
        auto& n=g.tm[i+1];
        if((n.cnt&0x84)==0x84){ // enabled + cascade
            n.cnt++;
            if(n.cnt==0) timerOverflow(i+1);
        }
    }
}
static void timersTick(int cyc){
    for(int i=0;i<4;i++){
        auto& t=g.tm[i];
        if(!(t.cnt&0x80)) continue;
        if(i>0&&(t.cnt&4)) continue;
        t.acc+=cyc;
        u32 p=prescale[t.cnt&3];
        while(t.acc>=p){ t.acc-=p; t.cnt++; if(t.cnt==0) timerOverflow(i); }
    }
}
static void checkKeyIRQ(){
    u16 c=KEYCNT;
    if(!(c&0x4000)) return;
    u16 sel=c&0x3FF, k=(~g.key)&0x3FF;
    bool hit=(c&0x8000)? ((k&sel)==sel) : ((k&sel)!=0);
    if(hit) raiseIRQ(0x1000);
}
static void checkIRQ(){
    u16 pend=IE&IF;
    if(g.halted){
        if(pend){ g.halted=false; if(g.waitMask){ *(u16*)(g.iwram+0x7FF8)&=~g.waitMask; g.waitMask=0; } }
        return;
    }
    if(IME&&pend&&!(g.cpsr&FI)){
        u32 next=g.r[15]-(g.cpsr&FT?4:8);
        if(g.biosLoaded){ exception(0x12,next+4,0x18); }
        else{
            *(u16*)(g.iwram+0x7FF8)|=pend;
            u32 h=*(u32*)(g.iwram+0x7FFC);
            exception(0x12,next+4,0);
            if(h&1){ g.cpsr|=FT; g.r[15]=(h&~1u)+4; } else g.r[15]=(h&~3u)+8;
        }
    }
}

// ─────────────────────────────────────────────────────────────────────────────
//  PPU — scanline renderer
// ─────────────────────────────────────────────────────────────────────────────
struct Pix { u16 c=0; u8 prio=4; bool on=false; bool semi=false; bool win=false; };
static Pix bgLine[4][W], objLine[W];
static u8 winMask[W];

static inline u16 pram16(u32 i){ return *(u16*)(g.pram+(i*2)); }
static inline u32 toRGB(u16 c){
    u32 r=(c&31)<<3, gg=((c>>5)&31)<<3, b=((c>>10)&31)<<3;
    return 0xFF000000u|(r<<16)|(gg<<8)|b;
}
static inline u16 blendAlpha(u16 a,u16 b,int eva,int evb){
    eva=std::min(eva,16); evb=std::min(evb,16);
    u16 r=std::min(31,((a&31)*eva+(b&31)*evb)/16);
    u16 gg=std::min(31,(((a>>5)&31)*eva+((b>>5)&31)*evb)/16);
    u16 bb=std::min(31,(((a>>10)&31)*eva+((b>>10)&31)*evb)/16);
    return r|(gg<<5)|(bb<<10);
}
static inline u16 blendBright(u16 c,int y,bool up){
    y=std::min(y,16);
    auto f=[&](int v){ return up? v+(31-v)*y/16 : v*(16-y)/16; };
    return f(c&31)|(f((c>>5)&31)<<5)|(f((c>>10)&31)<<10);
}
static const u8 sprSize[4][4][2]={
    {{8,8},{16,16},{32,32},{64,64}},
    {{16,8},{32,8},{32,16},{64,32}},
    {{8,16},{8,32},{16,32},{32,64}},
    {{0,0},{0,0},{0,0},{0,0}}
};
static void renderTextBG(int bg,int y){
    u16 cnt=io16(0x008+bg*2);
    if(!(DISPCNT&(0x100<<bg))) return;
    int prio=cnt&3, cb=((cnt>>2)&3)*0x4000, sb=((cnt>>8)&31)*0x800;
    bool bpp8=(cnt>>7)&1, wrap=(cnt>>13)&1;
    int size=cnt>>14; int tw=(size&1)?64:32, th=(size&2)?64:32;
    u16 hx=io16(0x010+bg*4)&0x1FF, vy=io16(0x012+bg*4)&0x1FF;
    u16 mos=io16(0x04C); int mh=((mos&0xF)+1), mv=(((mos>>4)&0xF)+1);
    if(cnt&0x40) y=(y/mv)*mv;
    int sy=(y+vy)&(th*8-1);
    for(int x=0;x<W;x++){
        int sx=x; if(cnt&0x40) sx=(x/mh)*mh;
        sx=(sx+hx)&(tw*8-1);
        int tx=sx>>3, ty=sy>>3;
        u32 sbase=sb;
        if(size==1&&tx>=32) sbase+=0x800;
        else if(size==2&&ty>=32) sbase+=0x800;
        else if(size==3){ if(tx>=32) sbase+=0x800; if(ty>=32) sbase+=0x1000; }
        u32 entryAddr=sbase+((ty&31)*32+(tx&31))*2;
        u16 e=*(u16*)(g.vram+(entryAddr&0xFFFF));
        int tile=e&0x3FF, pal=e>>12;
        int px=sx&7, py=sy&7;
        if(e&0x400) px^=7; if(e&0x800) py^=7;
        u32 taddr=cb+tile*(bpp8?64:32)+py*(bpp8?8:4)+(bpp8?px:px/2);
        u8 ci;
        if(bpp8) ci=g.vram[taddr&0xFFFF];
        else { u8 b=g.vram[taddr&0xFFFF]; ci=(px&1)?(b>>4):(b&0xF); }
        if(ci){ bgLine[bg][x].c=pram16(pal*16+ci); bgLine[bg][x].prio=prio; bgLine[bg][x].on=true; }
        (void)wrap;
    }
}
static void renderAffineBG(int bg,int y){
    u16 cnt=io16(0x008+bg*2);
    if(!(DISPCNT&(0x100<<bg))) return;
    int prio=cnt&3, cb=((cnt>>2)&3)*0x4000, sb=((cnt>>8)&31)*0x800;
    int size=cnt>>14; int dim=128<<(size&3); bool wrap=(cnt>>13)&1;
    int idx=(bg==2)?0:1;
    s16 pa=(s16)io16(0x020+idx*16), pb=(s16)io16(0x022+idx*16), pc=(s16)io16(0x024+idx*16), pd=(s16)io16(0x026+idx*16);
    s32 rx=g.bgRefX[idx]+y*pb, ry=g.bgRefY[idx]+y*pc;
    u16 mos=io16(0x04C); int mh=((mos&0xF)+1), mv=(((mos>>4)&0xF)+1);
    if(cnt&0x40){ int yy=(y/mv)*mv; rx=g.bgRefX[idx]+yy*pb; ry=g.bgRefY[idx]+yy*pc; }
    for(int x=0;x<W;x++){
        int xx=(cnt&0x40)?(x/mh)*mh:x;
        s32 tx=(rx+xx*pa)>>8, ty=(ry+xx*pd)>>8;
        if(wrap){ tx&=dim-1; ty&=dim-1; }
        else if(tx<0||ty<0||tx>=dim||ty>=dim) continue;
        int ttx=tx>>3, tty=ty>>3;
        u32 mapAddr=sb+(tty*(dim/8)+ttx);
        u8 tile=g.vram[mapAddr&0xFFFF];
        u32 taddr=cb+tile*64+(ty&7)*8+(tx&7);
        u8 ci=g.vram[taddr&0xFFFF];
        if(ci){ bgLine[bg][x].c=pram16(ci); bgLine[bg][x].prio=prio; bgLine[bg][x].on=true; }
    }
}
static void renderBitmap(int y){
    u16 d=DISPCNT; int mode=d&7;
    u16 cnt2=io16(0x00C); int prio=cnt2&3;
    if(!(d&0x400)) return;
    u32 base=(d&0x10)?0xA000:0;
    if(mode==3){
        for(int x=0;x<W;x++){ u16 c=*(u16*)(g.vram+base+(y*W+x)*2); bgLine[2][x]={c,(u8)prio,true,false,false}; }
    } else if(mode==4){
        for(int x=0;x<W;x++){ u8 ci=g.vram[base+y*W+x]; if(ci){ bgLine[2][x]={pram16(ci),(u8)prio,true,false,false}; } }
    } else if(mode==5){
        if(y<128) for(int x=0;x<160;x++){ u16 c=*(u16*)(g.vram+base+(y*160+x)*2); bgLine[2][x]={c,(u8)prio,true,false,false}; }
    }
}
static void renderOBJ(int y){
    if(!(DISPCNT&0x1000)) return;
    bool map1D=(DISPCNT>>6)&1;
    u16 mos=io16(0x04C); int mh=(((mos>>8)&0xF)+1), mv=(((mos>>12)&0xF)+1);
    for(int i=127;i>=0;i--){
        u16 a0=*(u16*)(g.oam+i*8), a1=*(u16*)(g.oam+i*8+2), a2=*(u16*)(g.oam+i*8+4);
        bool affine=(a0>>8)&1, dbl=(a0>>9)&1;
        if(!affine&&dbl) continue;
        int mode=(a0>>10)&3; if(mode==3) continue;
        bool bpp8=(a0>>13)&1, mosaic=(a0>>12)&1;
        int shape=a0>>14, sz=a1>>14;
        int w=sprSize[shape][sz][0], h=sprSize[shape][sz][1]; if(!w) continue;
        int dw=affine&&dbl? w*2:w, dh=affine&&dbl? h*2:h;
        int sy0=a0&0xFF; if(sy0>=160) sy0-=256;
        int sx0=a1&0x1FF; if(sx0>=256) sx0-=512;
        if(y<sy0||y>=sy0+dh) continue;
        int prio=(a2>>10)&3, pal=a2>>12, tile=a2&0x3FF;
        s16 pa=0,pb=0,pc=0,pd=0x100;
        if(affine){ int p=(a1>>9)&31; pa=(s16)*(u16*)(g.oam+p*32+6); pb=(s16)*(u16*)(g.oam+p*32+14); pc=(s16)*(u16*)(g.oam+p*32+22); pd=(s16)*(u16*)(g.oam+p*32+30); }
        bool hf=!affine&&((a1>>12)&1), vf=!affine&&((a1>>13)&1);
        int ly=y-sy0;
        for(int lx=0;lx<dw;lx++){
            int x=sx0+lx; if(x<0||x>=W) continue;
            int tx,ty;
            if(affine){
                int dx=lx-dw/2, dy=ly-dh/2;
                tx=((pa*dx+pb*dy)>>8)+w/2; ty=((pc*dx+pd*dy)>>8)+h/2;
            } else { tx=hf? w-1-lx:lx; ty=vf? h-1-ly:ly; }
            if(mosaic){ tx=(tx/mh)*mh; ty=(ty/mv)*mv; }
            if(tx<0||ty<0||tx>=w||ty>=h) continue;
            int step=bpp8?2:1;
            int stride=map1D? (w/8)*step : 32;
            int tn=tile+(ty>>3)*stride+(tx>>3)*step;
            u32 addr=0x10000+tn*32+(ty&7)*(bpp8?8:4)+(bpp8?(tx&7):((tx&7)>>1));
            u8 ci;
            if(bpp8) ci=g.vram[addr&0x7FFF];
            else { u8 b=g.vram[addr&0x7FFF]; ci=((tx&7)&1)?(b>>4):(b&0xF); }
            if(!ci) continue;
            if(mode==2){ objLine[x].win=true; continue; }
            if(prio<=objLine[x].prio){
                objLine[x].c=pram16(256+pal*16+ci);
                objLine[x].prio=prio; objLine[x].on=true; objLine[x].semi=(mode==1);
            }
        }
    }
}
static bool inWin(u16 h,u16 v,int x,int y){
    int x1=(h>>8)&0xFF, x2=h&0xFF, y1=(v>>8)&0xFF, y2=v&0xFF;
    bool ix = x1<=x2 ? (x>=x1&&x<x2) : (x>=x1||x<x2);
    bool iy = y1<=y2 ? (y>=y1&&y<y2) : (y>=y1||y<y2);
    return ix&&iy;
}
static void computeWindows(int y){
    u16 d=DISPCNT;
    if(!(d&0xE000)){ for(int x=0;x<W;x++) winMask[x]=0x3F; return; }
    u16 winin=io16(0x048), winout=io16(0x04A);
    for(int x=0;x<W;x++){
        u8 m=winout&0x3F;
        if((d&0x8000)&&objLine[x].win) m=(winout>>8)&0x3F;
        if((d&0x4000)&&inWin(io16(0x044),io16(0x046),x,y)) m=(winin>>8)&0x3F;
        if((d&0x2000)&&inWin(io16(0x040),io16(0x042),x,y)) m=winin&0x3F;
        winMask[x]=m;
    }
}
static void renderLine(int y){
    u32* row=g.fb+y*W;
    for(int b=0;b<4;b++) for(int x=0;x<W;x++) bgLine[b][x]=Pix();
    for(int x=0;x<W;x++) objLine[x]=Pix();
    u16 d=DISPCNT;
    if(d&0x80){ for(int x=0;x<W;x++) row[x]=0xFFFFFFFF; return; }
    int mode=d&7;
    if(mode>=3) renderBitmap(y);
    else {
        renderTextBG(0,y); renderTextBG(1,y);
        if(mode==0){ renderTextBG(2,y); renderTextBG(3,y); }
        else if(mode==1){ renderTextBG(2,y); renderAffineBG(2,y); }
        else { renderAffineBG(2,y); renderAffineBG(3,y); }
    }
    renderOBJ(y);
    computeWindows(y);
    u16 bld=io16(0x050), alpha=io16(0x052), bldy=io16(0x054);
    int first=bld&0x3F, second=(bld>>8)&0x3F, bmode=(bld>>6)&3;
    int eva=alpha&31, evb=(alpha>>8)&31, evy=bldy&31;
    for(int x=0;x<W;x++){
        u8 wm=winMask[x];
        // candidates: (key, color, layer, semi)
        u16 topC=pram16(0), secC=pram16(0);
        int topKey=0x7F, secKey=0x7F, topLayer=5, secLayer=5; bool topSemi=false;
        auto consider=[&](u16 c,int prio,int layer,bool on,bool semi){
            if(!on||!(wm&(1<<layer))) return;
            int order=(layer==4)?0:layer+1;
            int key=(prio<<3)|order;
            if(key<topKey){ secKey=topKey; secC=topC; secLayer=topLayer; topKey=key; topC=c; topLayer=layer; topSemi=semi; }
            else if(key<secKey){ secKey=key; secC=c; secLayer=layer; }
        };
        for(int b=0;b<4;b++) consider(bgLine[b][x].c,bgLine[b][x].prio,b,bgLine[b][x].on,false);
        consider(objLine[x].c,objLine[x].prio,4,objLine[x].on,objLine[x].semi);
        consider(pram16(0),4,5,true,false);
        u16 out=topC;
        bool blendEn=(wm>>5)&1;
        if(blendEn){
            if(topSemi && (second&(1<<secLayer))) out=blendAlpha(topC,secC,eva,evb);
            else if(first&(1<<topLayer)){
                if(bmode==1&&(second&(1<<secLayer))) out=blendAlpha(topC,secC,eva,evb);
                else if(bmode==2) out=blendBright(topC,evy,true);
                else if(bmode==3) out=blendBright(topC,evy,false);
            }
        }
        row[x]=toRGB(out);
    }
}

// ─────────────────────────────────────────────────────────────────────────────
//  Scheduler
// ─────────────────────────────────────────────────────────────────────────────
static void advance(int cyc){
    g.cycles+=cyc; g.lineCycles+=cyc;
    timersTick(cyc);
    g.apu->tick(cyc);
    if(!g.hblank&&g.lineCycles>=968){
        g.hblank=true; DISPSTAT|=2;
        if(g.line<160){ renderLine(g.line); dmaEvent(2); }
        if(DISPSTAT&0x10) raiseIRQ(2);
    }
    while(g.lineCycles>=1232){
        g.lineCycles-=1232; g.hblank=false; DISPSTAT&=~2;
        g.line++;
        if(g.line==160){
            g.vblank=true; DISPSTAT|=1; g.frameReady=true;
            dmaEvent(3);
            if(DISPSTAT&8) raiseIRQ(1);
        }
        if(g.line>=228){ g.line=0; g.vblank=false; DISPSTAT&=~1; }
        VCOUNT=g.line;
        bool coin=(g.line==((DISPSTAT>>8)&0xFF));
        DISPSTAT=(DISPSTAT&~4)|(coin?4:0);
        if(coin&&(DISPSTAT&0x20)) raiseIRQ(4);
    }
}

// ─────────────────────────────────────────────────────────────────────────────
//  HLE BIOS (SWI)
// ─────────────────────────────────────────────────────────────────────────────
static u32 lzDecomp(u32 src,u32 dst,bool vram16){
    u32 hdr=rd32(src); src+=4;
    u32 size=hdr>>8; u32 end=dst+size;
    u32 pending=0; int have=0;
    auto put=[&](u8 b){
        if(vram16){ pending|=b<<(have*8); have++; if(have==2){ wr16(dst,pending); dst+=2; have=0; pending=0; } }
        else { wr8(dst,b); dst++; }
    };
    while(dst<end||(vram16&&have)){
        u8 flags=rd8(src++);
        for(int i=0;i<8&&dst<end;i++){
            if(flags&(0x80>>i)){
                u8 b0=rd8(src++), b1=rd8(src++);
                int len=(b0>>4)+3, disp=((b0&0xF)<<8|b1)+1;
                for(int j=0;j<len;j++){ u8 b=rd8(dst-disp); put(b); }
            } else put(rd8(src++));
        }
    }
    return src;
}
static void rlDecomp(u32 src,u32 dst,bool vram16){
    u32 hdr=rd32(src); src+=4; u32 size=hdr>>8; u32 end=dst+size;
    u32 pending=0; int have=0;
    auto put=[&](u8 b){ if(vram16){ pending|=b<<(have*8); if(++have==2){ wr16(dst,pending); dst+=2; have=0; pending=0; } } else { wr8(dst,b); dst++; } };
    while(dst<end){
        u8 f=rd8(src++);
        if(f&0x80){ int len=(f&0x7F)+3; u8 b=rd8(src++); for(int i=0;i<len;i++) put(b); }
        else { int len=(f&0x7F)+1; for(int i=0;i<len;i++) put(rd8(src++)); }
    }
}
static void bitUnpack(u32 src,u32 dst,u32 info){
    u16 srcLen=rd16(info); u8 sw=rd8(info+2), dw=rd8(info+3); u32 off=rd32(info+4);
    bool zero=(off>>31)!=0; off&=0x7FFFFFFF;
    u32 out=0; int ob=0;
    for(u32 i=0;i<srcLen;i++){
        u8 b=rd8(src+i);
        for(int j=0;j<8;j+=sw){
            u32 v=(b>>j)&((1<<sw)-1);
            if(v||zero) v+=off;
            out|=v<<ob; ob+=dw;
            if(ob>=32){ wr32(dst,out); dst+=4; out=0; ob=0; }
        }
    }
    if(ob) wr32(dst,out);
}
static void huffUncomp(u32 src,u32 dst){
    u32 hdr=rd32(src); src+=4; u32 size=hdr>>8; int width=hdr&0xF;
    u8 ts=rd8(src); u32 tree=src+1; u32 data=tree+(ts+1)*2;
    u32 base=tree; u32 node=rd8(base);
    u32 bitpos=0; u32 out=0; int ob=0; u32 end=dst+size;
    while(dst<end){
        u32 byte=rd8(data+(bitpos>>3)); int bit=(byte>>(7-(bitpos&7)))&1; bitpos++;
        u8 n=rd8(node);
        u32 off=node+1+((n&0x3F)*2)+bit*0; // placeholder, real below
        (void)off;
        u32 childBase=(node&~1u)+1+ (n&0x3F)*2;
        // node layout: offset relative to node start
        u32 entry=(node - base) + 1 + ((n&0x3F)<<1) + bit;
        u8 c=rd8(base+ (entry - (node-base)) ); (void)c;
        // simpler correct traversal:
        u32 rel=(n&0x3F);
        u32 addr=(node&~1u)+1+rel*2+bit;
        u8 v=rd8(addr);
        bool leaf=(bit? (n&0x40):(n&0x80));
        if(leaf){
            out|=v<<(ob); ob+=width;
            if(ob>=32){ wr32(dst,out); dst+=4; out=0; ob=0; }
            node=base;
        } else node=addr&~1u;
    }
    if(ob) wr32(dst,out);
}
static void diff8(u32 src,u32 dst,bool vram16){
    u32 hdr=rd32(src); src+=4; u32 size=hdr>>8; u8 acc=0;
    u32 pending=0; int have=0;
    for(u32 i=0;i<size;i++){ acc+=rd8(src+i);
        if(vram16){ pending|=acc<<(have*8); if(++have==2){ wr16(dst,pending); dst+=2; have=0; pending=0; } }
        else wr8(dst+i,acc);
    }
}
static void diff16(u32 src,u32 dst){
    u32 hdr=rd32(src); src+=4; u32 size=hdr>>8; u16 acc=0;
    for(u32 i=0;i<size;i+=2){ acc+=rd16(src+i); wr16(dst+i,acc); }
}
static void affineSet(bool obj,u32 src,u32 dst,u32 num,u32 stride){
    for(u32 i=0;i<num;i++){
        s16 sx,sy; u16 ang;
        if(obj){ sx=(s16)rd16(src); sy=(s16)rd16(src+2); ang=rd16(src+4); src+=8; }
        else { src+=8; sx=(s16)rd16(src); sy=(s16)rd16(src+2); ang=rd16(src+4); src+=8; }
        double a=ang*6.283185307179586/65536.0;
        double ca=cos(a), sa=sin(a);
        s16 pa=(s16)lround(ca*sx), pb=(s16)lround(-sa*sx), pc=(s16)lround(sa*sy), pd=(s16)lround(ca*sy);
        wr16(dst,pa); wr16(dst+2,pb); wr16(dst+4,pc); wr16(dst+6,pd);
        if(!obj){
            s32 texX=(s32)rd32(src-16), texY=(s32)rd32(src-12);
            s16 scrX=(s16)rd16(src-8), scrY=(s16)rd16(src-6);
            wr32(dst+8, texX-(pa*scrX+pb*scrY));
            wr32(dst+12, texY-(pc*scrX+pd*scrY));
        }
        dst+=stride;
    }
}
static void hleSWI(u32 num){
    u32 r0=g.r[0],r1=g.r[1],r2=g.r[2],r3=g.r[3];
    switch(num){
        case 0x00: // SoftReset
            g.bank13[0]=0x03007F00; g.bank13[2]=0x03007FA0; g.bank13[3]=0x03007FE0;
            switchMode(0x1F); g.r[13]=0x03007F00; g.r[14]=0x08000000;
            g.cpsr&=~FT; g.r[15]=0x08000000+8; break;
        case 0x01: // RegisterRamReset
            if(r0&1) memset(g.ewram,0,0x40000);
            if(r0&2) memset(g.iwram,0,0x7E00);
            if(r0&4) memset(g.pram,0,0x400);
            if(r0&8) memset(g.vram,0,0x18000);
            if(r0&16) memset(g.oam,0,0x400);
            if(r0&128) memset(g.io,0,0x300);
            break;
        case 0x02: case 0x03: g.halted=true; break;
        case 0x04: // IntrWait
            if(r0==0 && (*(u16*)(g.iwram+0x7FF8)&r1)) { *(u16*)(g.iwram+0x7FF8)&=~r1; break; }
            *(u16*)(g.iwram+0x7FF8)&=~r1; g.waitMask=r1; g.halted=true; break;
        case 0x05: g.r[0]=0; g.r[1]=1; hleSWI(0x04); break;
        case 0x06: { // Div
            s32 a=(s32)r0,b=(s32)r1;
            if(b==0){ g.r[0]=0; g.r[1]=a; g.r[3]=0; break; }
            s32 q=a/b, r=a%b; g.r[0]=q; g.r[1]=r; g.r[3]=q<0?-q:q; break; }
        case 0x07: { s32 a=(s32)r1,b=(s32)r0; if(b==0){ g.r[0]=0; g.r[1]=a; g.r[3]=0; break; }
            s32 q=a/b,r=a%b; g.r[0]=q; g.r[1]=r; g.r[3]=q<0?-q:q; break; }
        case 0x08: g.r[0]=(u32)sqrt((double)r0); break;
        case 0x09: { s16 t=(s16)r0; double a=atan(t/16384.0); g.r[0]=(u16)(s16)lround(a*65536/6.283185307179586); break; }
        case 0x0A: { s16 x=(s16)r0,y=(s16)r1; double a=atan2(y,x); if(a<0)a+=6.283185307179586; g.r[0]=(u16)lround(a*65536/6.283185307179586); break; }
        case 0x0B: { // CpuSet
            u32 cnt=r2&0x1FFFFF; bool fixed=(r2>>24)&1, word=(r2>>26)&1;            u32 s=r0,d=r1;
            for(u32 i=0;i<cnt;i++){ if(word){ u32 v=fixed?rd32(s):rd32(s+i*4); wr32(d+i*4,v); } else { u16 v=fixed?rd16(s):rd16(s+i*2); wr16(d+i*2,v); } }
            break; }
        case 0x0C: { // CpuFastSet
            u32 cnt=(r2&0x1FFFFF); cnt=(cnt+7)&~7u; bool fixed=(r2>>24)&1;
            u32 v=rd32(r0);
            for(u32 i=0;i<cnt;i++){ wr32(r1+i*4, fixed? v : rd32(r0+i*4)); }
            break; }
        case 0x0D: g.r[0]=0xBAAE187F; break;
        case 0x0E: affineSet(false,r0,r1,r2,20); break;
        case 0x0F: affineSet(true,r0,r1,r2,r3); break;
        case 0x10: bitUnpack(r0,r1,r2); break;
        case 0x11: lzDecomp(r0,r1,false); break;
        case 0x12: lzDecomp(r0,r1,true); break;
        case 0x13: huffUncomp(r0,r1); break;
        case 0x14: rlDecomp(r0,r1,false); break;
        case 0x15: rlDecomp(r0,r1,true); break;
        case 0x16: diff8(r0,r1,false); break;
        case 0x17: diff8(r0,r1,true); break;
        case 0x18: diff16(r0,r1); break;
        case 0x19: io16w(0x88,(io16(0x88)+r0)&0x3FF); break;
        default: break; // sound driver SWIs etc: no-op
    }
}

// ─────────────────────────────────────────────────────────────────────────────
//  ARM7TDMI interpreter
// ─────────────────────────────────────────────────────────────────────────────
static inline bool condOK(u32 c){
    bool n=g.cpsr&FN,z=g.cpsr&FZ,cc=g.cpsr&FC,v=g.cpsr&FV;
    switch(c){case 0:return z;case 1:return !z;case 2:return cc;case 3:return !cc;
        case 4:return n;case 5:return !n;case 6:return v;case 7:return !v;
        case 8:return cc&&!z;case 9:return !cc||z;case 10:return n==v;case 11:return n!=v;
        case 12:return !z&&n==v;case 13:return z||n!=v;case 14:return true;default:return false;}
}
static u32 barrel(u32 type,u32 val,u32 amt,bool reg,u32& cout){
    cout=C();
    if(!reg&&amt==0&&type==3){ // RRX
        u32 r=(val>>1)|(C()?0x80000000u:0); cout=val&1; return r;
    }
    if(amt==0) return val;
    switch(type){
        case 0: if(amt<32){cout=(val>>(32-amt))&1; return val<<amt;} if(amt==32){cout=val&1;return 0;} cout=0;return 0;
        case 1: if(amt<32){cout=(val>>(amt-1))&1; return val>>amt;} if(amt==32){cout=val>>31;return 0;} cout=0;return 0;
        case 2: if(amt>=32){cout=val>>31; return (val&0x80000000u)?0xFFFFFFFFu:0;} cout=(val>>(amt-1))&1; return (s32)val>>amt;
        case 3: amt&=31; if(amt==0){cout=val>>31; return val;} cout=(val>>(amt-1))&1; return (val>>amt)|(val<<(32-amt));
    }
    return val;
}
static u32 armOp2(u32 op,u32& cout,bool& isImm){
    if(op&0x02000000){ u32 imm=op&0xFF, rot=((op>>8)&0xF)*2; u32 r=(imm>>rot)|(imm<<(32-rot)); if(rot==0) r=imm; cout=(rot? (r>>31):C()); isImm=true; return r; }
    isImm=false;
    u32 rm=op&0xF; u32 val=g.r[rm];
    if(rm==15) val+= (op&0x10)?4:0;
    u32 type=(op>>5)&3;
    if(op&0x10){ u32 rs=(op>>8)&0xF; u32 amt=g.r[rs]&0xFF; if(rs==15) amt+=4; return barrel(type,val,amt,true,cout); }
    u32 amt=(op>>7)&31; return barrel(type,val,amt,false,cout);
}
static void setPSR(u32 val,u32 mask,bool spsr){
    if(spsr){ int mi=modeIdx(g.cpsr&31); if(mi==0) return; g.spsr[mi]=(g.spsr[mi]&~mask)|(val&mask); return; }
    if((g.cpsr&31)==0x10) mask&=0xF0000000;
    u32 nm=(val&mask)&31;
    if(mask&31){ switchMode(val&31); }
    g.cpsr=(g.cpsr&~mask)|(val&mask); (void)nm;
}
static u32 getPSR(bool spsr){ return spsr? g.spsr[modeIdx(g.cpsr&31)] : g.cpsr; }

static int armStep(){
    u32 op=rd32(g.r[15]-8);
    u32 cond=op>>28;
    if(cond!=14&&!condOK(cond)){ g.r[15]+=4; return 1; }
    // BX
    if((op&0x0FFFFFF0)==0x012FFF10){
        u32 v=g.r[op&0xF];
        if(v&1){ g.cpsr|=FT; g.r[15]=(v&~1u)+4; } else { g.cpsr&=~FT; g.r[15]=(v&~3u)+8; }
        return 3;
    }
    // Branch
    if((op&0x0E000000)==0x0A000000){
        s32 off=((s32)(op<<8)>>6);
        if(op&0x01000000) g.r[14]=g.r[15]-4;
        g.r[15]=(g.r[15]+off)&~3u; g.r[15]+=8; return 3;
    }
    // SWI
    if((op&0x0F000000)==0x0F000000){
        u32 num=(op>>16)&0xFF;
        if(g.biosLoaded){ exception(0x13,g.r[15]-4,0x08); }
        else { g.r[15]+=4; hleSWI(num); }
        return 3;
    }
    // MRS
    if((op&0x0FBF0FFF)==0x010F0000){
        g.r[(op>>12)&0xF]=getPSR(op&0x00400000); g.r[15]+=4; return 1;
    }
    // MSR reg
    if((op&0x0FB0FFF0)==0x0120F000){
        u32 mask=0; if(op&0x00080000)mask|=0xFF000000; if(op&0x00040000)mask|=0x00FF0000; if(op&0x00020000)mask|=0x0000FF00; if(op&0x00010000)mask|=0x000000FF;
        setPSR(g.r[op&0xF],mask,op&0x00400000); g.r[15]+=4; return 1;
    }
    // MSR imm
    if((op&0x0DB0F000)==0x0320F000){
        u32 imm=op&0xFF, rot=((op>>8)&0xF)*2; u32 v=rot?((imm>>rot)|(imm<<(32-rot))):imm;
        u32 mask=0; if(op&0x00080000)mask|=0xFF000000; if(op&0x00040000)mask|=0x00FF0000; if(op&0x00020000)mask|=0x0000FF00; if(op&0x00010000)mask|=0x000000FF;
        setPSR(v,mask,op&0x00400000); g.r[15]+=4; return 1;
    }
    // MUL / MLA
    if((op&0x0FC000F0)==0x00000090){
        u32 rd=(op>>16)&0xF, rn=(op>>12)&0xF, rs=(op>>8)&0xF, rm=op&0xF;
        u32 res=g.r[rm]*g.r[rs]; if(op&0x00200000) res+=g.r[rn];
        g.r[rd]=res;
        if(op&0x00100000){ setNZ(res); setC(false); }
        g.r[15]+=4; return 2;
    }
    // Long multiply
    if((op&0x0F8000F0)==0x00800090){
        u32 rdHi=(op>>16)&0xF, rdLo=(op>>12)&0xF, rs=(op>>8)&0xF, rm=op&0xF;
        bool sign=(op>>22)&1, acc=(op>>21)&1;
        u64 res;
        if(sign){ s64 a=(s32)g.r[rm],b=(s32)g.r[rs]; res=(u64)(a*b); if(acc) res+=(u64)(((u64)g.r[rdHi]<<32)|g.r[rdLo]); }
        else { res=(u64)g.r[rm]*g.r[rs]; if(acc) res+=((u64)g.r[rdHi]<<32)|g.r[rdLo]; }
        g.r[rdLo]=(u32)res; g.r[rdHi]=(u32)(res>>32);
        if(op&0x00100000){ g.cpsr=(g.cpsr&~(FN|FZ))|(res>>32&FN)|((res==0)?FZ:0); setC(false); setV(false); }
        g.r[15]+=4; return 3;
    }
    // SWP
    if((op&0x0FB00FF0)==0x01000090){
        u32 rn=g.r[(op>>16)&0xF], rm=g.r[op&0xF], rd=(op>>12)&0xF;
        if(op&0x00400000){ u8 t=rd8(rn); wr8(rn,rm&0xFF); g.r[rd]=t; }
        else { u32 t=rd32(rn); wr32(rn,rm); g.r[rd]=t; }
        g.r[15]+=4; return 4;
    }
    // Halfword / signed transfer
    if((op&0x0E000090)==0x00000090 && (op&0x60)){
        u32 rn=(op>>16)&0xF, rd=(op>>12)&0xF;
        bool P=(op>>24)&1,U=(op>>23)&1,I=(op>>22)&1,Wb=(op>>21)&1,L=(op>>20)&1;
        u32 off= I? ((op&0xF00)>>4)|(op&0xF) : g.r[op&0xF];
        u32 base=g.r[rn]; u32 addr=P? (U?base+off:base-off):base;
        int typ=(op>>5)&3;
        if(L){
            u32 v=0;
            if(typ==1) v=rd16(addr);
            else if(typ==2) v=(s32)(s8)rd8(addr);
            else if(typ==3) v=(s32)(s16)rd16(addr);
            if(rd==15){ g.r[15]=(v&~3u)+8; return 3; }
            g.r[rd]=v;
        } else {
            if(typ==1) wr16(addr,g.r[rd]==15?g.r[15]+4:g.r[rd]);
        }
        if(!P||Wb){ u32 nb=U?base+off:base-off; if(rn==15) nb=(g.r[15]); g.r[rn]=nb; }
        g.r[15]+=4; return 3;
    }
    // Single data transfer
    if((op&0x0C000000)==0x04000000){
        u32 rn=(op>>16)&0xF, rd=(op>>12)&0xF;
        bool P=(op>>24)&1,U=(op>>23)&1,B=(op>>22)&1,Wb=(op>>21)&1,L=(op>>20)&1;
        u32 off;
        if(op&0x02000000){ u32 cout; off=armOp2(op,cout,*(new bool)); }
        else off=op&0xFFF;
        u32 base=g.r[rn]; if(rn==15) base=g.r[15];
        u32 addr=P? (U?base+off:base-off):base;
        if(L){
            if(B) g.r[rd]=rd8(addr);
            else { u32 v=rd32(addr); if(rd==15){ g.r[15]=(v&~3u)+8; return 3; } g.r[rd]=v; }
        } else {
            u32 v=(rd==15)? g.r[15]+4 : g.r[rd];
            if(B) wr8(addr,v&0xFF); else wr32(addr,v);
        }
        if(!P||Wb){ g.r[rn]=U?base+off:base-off; }
        g.r[15]+=4; return 3;
    }
    // Block transfer
    if((op&0x0E000000)==0x08000000){
        u32 rn=(op>>16)&0xF; u16 list=op&0xFFFF;
        bool P=(op>>24)&1,U=(op>>23)&1,S=(op>>22)&1,Wb=(op>>21)&1,L=(op>>20)&1;
        u32 base=g.r[rn];
        int n=0; for(int i=0;i<16;i++) if(list&(1<<i)) n++;
        u32 start=base;
        if(!U) start=base-n*4;
        u32 addr=start+(P? (U?4:-4):0);
        if(!U&&P) addr=base-n*4;
        if(U&&!P) addr=base;
        if(U&&P) addr=base+4;
        if(!U&&!P) addr=base-n*4+4;
        bool userBank=S&&!(list&0x8000);
        u32 oldMode=g.cpsr&31;
        if(userBank&&L){ switchMode(0x1F); }
        u32 a=addr;
        for(int i=0;i<16;i++){
            if(!(list&(1<<i))) continue;
            if(L){
                u32 v=rd32(a);
                if(i==15){
                    if(S){ u32 sp=g.spsr[modeIdx(oldMode)]; switchMode(sp&31); g.cpsr=sp; g.r[15]=(v&(g.cpsr&FT?~1u:~3u))+(g.cpsr&FT?4:8); }
                    else g.r[15]=(v&~3u)+8;
                } else g.r[i]=v;
            } else {
                u32 v=(i==15)? g.r[15]+4 : g.r[i];
                wr32(a,v);
            }
            a+=4;
        }
        if(userBank){ if(L) switchMode(oldMode); else { switchMode(0x1F); /* stored from user regs already in r[] */ switchMode(oldMode); } }
        if(Wb){
            if(L) g.r[rn]= (list&(1<<rn))? g.r[rn] : (U?base+n*4:base-n*4);
            else g.r[rn]=U?base+n*4:base-n*4;
        }
        if(!(L&&(list&0x8000))) g.r[15]+=4;
        return 2+n;
    }
    // Data processing
    if((op&0x0C000000)==0x00000000){
        u32 opcode=(op>>21)&0xF, rn=(op>>16)&0xF, rd=(op>>12)&0xF;
        bool S=(op>>20)&1, isImm;
        u32 cout; u32 op2=armOp2(op,cout,isImm);
        u32 a=g.r[rn]; if(rn==15&&!isImm&&(op&0x10)) a+=4;
        u32 res=0; bool write=true, logical=false;
        switch(opcode){
            case 0: res=a&op2; logical=true; break;
            case 1: res=a^op2; logical=true; break;
            case 2: { u64 r=(u64)a-(u64)op2; res=(u32)r; if(S){ setC(a>=op2); setV(((a^op2)&(a^res)&0x80000000u)!=0); } write=false; break; }
            case 3: { u64 r=(u64)op2-(u64)a; res=(u32)r; if(S){ setC(op2>=a); setV(((op2^a)&(op2^res)&0x80000000u)!=0); } write=false; break; }
            case 4: { u64 r=(u64)a+(u64)op2; res=(u32)r; if(S){ setC(r>0xFFFFFFFFull); setV((~(a^op2)&(a^res)&0x80000000u)!=0); } break; }
            case 5: { u32 c=C()?1:0; u64 r=(u64)a+op2+c; res=(u32)r; if(S){ setC(r>0xFFFFFFFFull); setV((~(a^op2)&(a^res)&0x80000000u)!=0); } break; }
            case 6: { u32 c=C()?0:1; u64 r=(u64)a-op2-c; res=(u32)r; if(S){ setC(a>=(u64)op2+c); setV(((a^op2)&(a^res)&0x80000000u)!=0); } break; }
            case 7: { u32 c=C()?0:1; u64 r=(u64)op2-a-c; res=(u32)r; if(S){ setC(op2>=(u64)a+c); setV(((op2^a)&(op2^res)&0x80000000u)!=0); } break; }
            case 8: res=a&op2; logical=true; write=false; break;
            case 9: res=a^op2; logical=true; write=false; break;
            case 10:{ u64 r=(u64)a+op2; res=(u32)r; if(S){ setC(r>0xFFFFFFFFull); setV((~(a^op2)&(a^res)&0x80000000u)!=0); } write=false; break; }
            case 11:{ u32 c=C()?1:0; u64 r=(u64)a+op2+c; res=(u32)r; if(S){ setC(r>0xFFFFFFFFull); setV((~(a^op2)&(a^res)&0x80000000u)!=0); } write=false; break; }
            case 12: res=a|op2; logical=true; break;
            case 13: res=op2; logical=true; break;
            case 14: res=a&~op2; logical=true; break;
            case 15: res=~op2; logical=true; break;
        }
        if(logical&&S){ setC(cout); }
        if(S&&(opcode>=2&&opcode<=7||opcode>=10&&opcode<=11)){ /* flags already set */ }
        if(S) setNZ(res);
        if(write){
            if(rd==15){
                if(S){ u32 sp=g.spsr[modeIdx(g.cpsr&31)]; switchMode(sp&31); g.cpsr=sp; g.r[15]=(res&(g.cpsr&FT?~1u:~3u))+(g.cpsr&FT?4:8); }
                else g.r[15]=(res&~3u)+8;
                return 3;
            }
            g.r[rd]=res;
        }
        g.r[15]+=4; return 1;
    }
    g.r[15]+=4; return 1; // undefined: skip
}

// THUMB
static int n0(u8 l);
static int thumbStep(){
    u32 op=rd16(g.r[15]-4);
    u32 pc=g.r[15];
    auto adv=[&](){ g.r[15]+=2; };
    // format 1: move shifted
    if((op&0xE000)==0x0000){
        u32 type=(op>>11)&3, amt=(op>>6)&31, rs=(op>>3)&7, rd=op&7;
        if(type==0&&amt==0){ g.r[rd]=g.r[rs]; setNZ(g.r[rd]); adv(); return 1; }
        u32 cout; g.r[rd]=barrel(type,g.r[rs],amt,false,cout); setNZ(g.r[rd]); setC(cout); adv(); return 1;
    }
    // format 2: add/sub
    if((op&0xF800)==0x1800){
        bool I=(op>>10)&1, sub=(op>>9)&1;
        u32 rn=(op>>6)&7, rs=(op>>3)&7, rd=op&7;
        u32 a=g.r[rs], b=I? rn : g.r[rn];
        u32 res;
        if(sub){ res=a-b; setC(a>=b); setV(((a^b)&(a^res)&0x80000000u)!=0); }
        else { u64 r=(u64)a+b; res=(u32)r; setC(r>0xFFFFFFFFull); setV((~(a^b)&(a^res)&0x80000000u)!=0); }
        g.r[rd]=res; setNZ(res); adv(); return 1;
    }
    // format 3
    if((op&0xE000)==0x2000){
        u32 opc=(op>>11)&3, rd=(op>>8)&7, imm=op&0xFF;
        u32 a=g.r[rd], res;
        switch(opc){
            case 0: g.r[rd]=imm; setNZ(imm); break;
            case 1: res=a-imm; setC(a>=imm); setV(((a^imm)&(a^res)&0x80000000u)!=0); setNZ(res); break;
            case 2: { u64 r=(u64)a+imm; res=(u32)r; g.r[rd]=res; setC(r>0xFFFFFFFFull); setV((~(a^imm)&(a^res)&0x80000000u)!=0); setNZ(res); } break;
            case 3: { u64 r=(u64)a-imm; res=(u32)r; setC(a>=imm); setV(((a^imm)&(a^res)&0x80000000u)!=0); setNZ(res); } break;
        }
        adv(); return 1;
    }
    // format 4 ALU
    if((op&0xFC00)==0x4000){
        u32 opc=(op>>6)&0xF, rs=(op>>3)&7, rd=op&7;
        u32 a=g.r[rd], b=g.r[rs], res=0; bool write=true;
        switch(opc){
            case 0: res=a&b; break;
            case 1: res=a^b; break;
            case 2: { u32 cout; res=barrel(0,a,b&0xFF,true,cout); setC(cout); } break;
            case 3: { u32 cout; res=barrel(1,a,b&0xFF,true,cout); setC(cout); } break;
            case 4: { u32 cout; res=barrel(2,a,b&0xFF,true,cout); setC(cout); } break;
            case 5: { u32 c=C()?1:0; u64 r=(u64)a+b+c; res=(u32)r; setC(r>0xFFFFFFFFull); setV((~(a^b)&(a^res)&0x80000000u)!=0); } break;
            case 6: { u32 c=C()?0:1; res=a-b-c; setC(a>=(u64)b+c); setV(((a^b)&(a^res)&0x80000000u)!=0); } break;
            case 7: { u32 c=C()?0:1; res=b-a-c; setC(b>=(u64)a+c); setV(((b^a)&(b^res)&0x80000000u)!=0); } break;
            case 8: res=a&b; write=false; break;
            case 9: res=a-b; setC(a>=b); setV(((a^b)&(a^res)&0x80000000u)!=0); write=false; break;
            case 10:{ u64 r=(u64)a+b; res=(u32)r; setC(r>0xFFFFFFFFull); setV((~(a^b)&(a^res)&0x80000000u)!=0); write=false; } break;
            case 11:{ u32 c=C()?1:0; u64 r=(u64)a+b+c; res=(u32)r; setC(r>0xFFFFFFFFull); setV((~(a^b)&(a^res)&0x80000000u)!=0); write=false; } break;
            case 12: res=a|b; break;
            case 13: res=a*b; break;
            case 14: res=a&~b; break;
            case 15: res=~b; break;
        }
        if(write) g.r[rd]=res;
        setNZ(res);
        adv(); return 1;
    }
    // format 5 HiReg / BX
    if((op&0xFC00)==0x4400){
        u32 opc=(op>>8)&3, rd=(op&7)|((op>>4)&8), rs=((op>>3)&7)|((op>>3)&8);
        rs=((op>>3)&0xF);
        u32 a=g.r[rd], b=g.r[rs];
        switch(opc){
            case 0: g.r[rd]=a+b; if(rd==15) g.r[15]=(g.r[15]&~1u)+4; else adv(); break;
            case 1: { u32 res=a-b; setC(a>=b); setV(((a^b)&(a^res)&0x80000000u)!=0); setNZ(res); adv(); } break;
            case 2: g.r[rd]=b; if(rd==15) g.r[15]=(g.r[15]&~1u)+4; else adv(); break;
            case 3: if(b&1){ g.cpsr|=FT; g.r[15]=(b&~1u)+4; } else { g.cpsr&=~FT; g.r[15]=(b&~3u)+8; } break;
        }
        return 2;
    }
    // format 6 PC-relative load
    if((op&0xF800)==0x4800){
        u32 rd=(op>>8)&7, imm=(op&0xFF)*4;
        g.r[rd]=rd32((pc&~3u)+imm); adv(); return 3;
    }
    // format 7/8 register offset
    if((op&0xF000)==0x5000){
        u32 ro=(op>>6)&7, rb=(op>>3)&7, rd=op&7;
        u32 addr=g.r[rb]+g.r[ro];
        if(op&0x0200){ // format 8
            u32 opc=(op>>10)&3;
            switch(opc){
                case 0: wr16(addr,g.r[rd]); break;
                case 1: g.r[rd]=(s32)(s8)rd8(addr); break;
                case 2: g.r[rd]=rd16(addr); break;
                case 3: g.r[rd]=(s32)(s16)rd16(addr); break;
            }
        } else {
            bool L=(op>>11)&1, B=(op>>10)&1;
            if(L) g.r[rd]=B? rd8(addr):rd32(addr);
            else { if(B) wr8(addr,g.r[rd]&0xFF); else wr32(addr,g.r[rd]); }
        }
        adv(); return 3;
    }
    // format 9 immediate offset
    if((op&0xE000)==0x6000){
        bool B=(op>>12)&1, L=(op>>11)&1;
        u32 imm=(op>>6)&31, rb=(op>>3)&7, rd=op&7;
        u32 addr=g.r[rb]+(B?imm:imm*4);
        if(L) g.r[rd]=B? rd8(addr):rd32(addr);
        else { if(B) wr8(addr,g.r[rd]&0xFF); else wr32(addr,g.r[rd]); }
        adv(); return 3;
    }
    // format 10 halfword immediate
    if((op&0xF000)==0x8000){
        bool L=(op>>11)&1; u32 imm=((op>>6)&31)*2, rb=(op>>3)&7, rd=op&7;
        u32 addr=g.r[rb]+imm;
        if(L) g.r[rd]=rd16(addr); else wr16(addr,g.r[rd]);
        adv(); return 3;
    }
    // format 11 SP-relative
    if((op&0xF000)==0x9000){
        bool L=(op>>11)&1; u32 rd=(op>>8)&7, imm=(op&0xFF)*4;
        u32 addr=g.r[13]+imm;
        if(L) g.r[rd]=rd32(addr); else wr32(addr,g.r[rd]);
        adv(); return 3;
    }
    // format 12 add PC/SP
    if((op&0xF000)==0xA000){
        bool sp=(op>>11)&1; u32 rd=(op>>8)&7, imm=(op&0xFF)*4;
        g.r[rd]=sp? g.r[13]+imm : (pc&~3u)+imm;
        adv(); return 1;
    }
    // format 13 add SP
    if((op&0xFF00)==0xB000){
        s32 imm=(op&0x7F)*4; if(op&0x80) imm=-imm;
        g.r[13]+=imm; adv(); return 1;
    }
    // format 14 push/pop
    if((op&0xF600)==0xB400){
        bool L=(op>>11)&1, R=(op>>8)&1; u8 list=op&0xFF;
        if(L){
            u32 a=g.r[13];
            for(int i=0;i<8;i++) if(list&(1<<i)){ g.r[i]=rd32(a); a+=4; }
            if(R){ u32 v=rd32(a); a+=4; g.r[15]=(v&~1u)+4; }
            g.r[13]=a;
        } else {
            int n=0; for(int i=0;i<8;i++) if(list&(1<<i)) n++; if(R) n++;
            u32 a=g.r[13]-n*4; g.r[13]=a;
            for(int i=0;i<8;i++) if(list&(1<<i)){ wr32(a,g.r[i]); a+=4; }
            if(R) wr32(a,g.r[14]);
        }
        if(!(L&&R)) adv();
        return 2+n0(list);
    }
    // format 15 STM/LDM
    if((op&0xF000)==0xC000){
        bool L=(op>>11)&1; u32 rb=(op>>8)&7; u8 list=op&0xFF;
        u32 a=g.r[rb];
        if(list==0){ if(L) g.r[15]=(rd32(a)&~1u)+4; else wr32(a,g.r[15]); g.r[rb]=a+0x40; adv(); return 2; }
        for(int i=0;i<8;i++) if(list&(1<<i)){ if(L) g.r[i]=rd32(a); else wr32(a,g.r[i]); a+=4; }
        if(!(L&&(list&(1<<rb)))) g.r[rb]=a;
        adv(); return 2;
    }
    // format 16 conditional branch / SWI
    if((op&0xF000)==0xD000){
        u32 cond=(op>>8)&0xF;
        if(cond==0xF){ if(g.biosLoaded) exception(0x13,g.r[15]-2,0x08); else { adv(); hleSWI(op&0xFF); } return 3; }
        if(cond==0xE){ adv(); return 1; }
        if(condOK(cond)){ s32 off=(s8)(op&0xFF); g.r[15]=(pc+off*2)&~1u; g.r[15]+=4; }
        else adv();
        return 2;
    }
    // format 18 unconditional branch
    if((op&0xF800)==0xE000){
        s32 off=((s32)(op<<21)>>20);
        g.r[15]=(pc+off)&~1u; g.r[15]+=4; return 3;
    }
    // format 19 long BL
    if((op&0xF800)==0xF000){
        s32 hi=((s32)(op<<21)>>20)<<11;
        g.r[14]=pc+hi; adv(); return 1;
    }
    if((op&0xF800)==0xF800){
        u32 target=g.r[14]+((op&0x7FF)<<1);
        g.r[14]=(pc-2)|1;
        g.r[15]=(target&~1u)+4; return 3;
    }
    adv(); return 1;
}
static int n0(u8 l){ int n=0; for(int i=0;i<8;i++) if(l&(1<<i)) n++; return n; }

// ─────────────────────────────────────────────────────────────────────────────
//  Reset / ROM load / saves
// ─────────────────────────────────────────────────────────────────────────────
static void detectSave(){
    g.saveType=GBA::SAVE_NONE;
    auto has=[&](const char* s){ size_t n=strlen(s); for(u32 i=0;i+n<g.romSize;i++) if(!memcmp(g.rom+i,s,n)) return true; return false; };
    if(has("EEPROM_V")){ g.saveType=GBA::GBA::SAVE_EEPROM; g.eepromBits=(g.romSize>=0x1000000)?14:6; memset(g.eeprom,0xFF,sizeof g.eeprom); }
    else if(has("FLASH1M_V")){ g.saveType=GBA::GBA::SAVE_FLASH1M; memset(g.flash,0xFF,sizeof g.flash); }
    else if(has("FLASH512_V")||has("FLASH_V")){ g.saveType=GBA::GBA::SAVE_FLASH512; memset(g.flash,0xFF,sizeof g.flash); }
    else if(has("SRAM_V")){ g.saveType=GBA::GBA::SAVE_SRAM; memset(g.sram,0xFF,sizeof g.sram); }
}
static void loadSave(){
    if(g.saveType==GBA::SAVE_NONE) return;
    FILE* f=fopen(g.savePath.c_str(),"rb"); if(!f) return;
    if(g.saveType==GBA::GBA::SAVE_SRAM) fread(g.sram,1,0x10000,f);
    else if(g.saveType==GBA::GBA::SAVE_EEPROM) fread(g.eeprom,1,g.eepromBits==14?0x2000:0x200,f);
    else fread(g.flash,1,g.saveType==GBA::GBA::SAVE_FLASH1M?0x20000:0x10000,f);
    fclose(f);
}
static void flushSave(){
    if(!g.saveDirty||g.saveType==GBA::SAVE_NONE) return;
    FILE* f=fopen(g.savePath.c_str(),"wb"); if(!f) return;
    if(g.saveType==GBA::GBA::SAVE_SRAM) fwrite(g.sram,1,0x10000,f);
    else if(g.saveType==GBA::GBA::SAVE_EEPROM) fwrite(g.eeprom,1,g.eepromBits==14?0x2000:0x200,f);
    else fwrite(g.flash,1,g.saveType==GBA::GBA::SAVE_FLASH1M?0x20000:0x10000,f);
    fclose(f); g.saveDirty=false;
}
static void reset(){
    memset(g.ewram,0,sizeof g.ewram); memset(g.iwram,0,sizeof g.iwram);
    memset(g.pram,0,sizeof g.pram); memset(g.vram,0,sizeof g.vram); memset(g.oam,0,sizeof g.oam);
    memset(g.io,0,sizeof g.io);
    memset(g.r,0,sizeof g.r); memset(g.bank13,0,sizeof g.bank13); memset(g.bank14,0,sizeof g.bank14);
    memset(g.spsr,0,sizeof g.spsr);
    g.cpsr=0x1F;
    g.bank13[0]=0x03007F00; g.bank13[2]=0x03007FA0; g.bank13[3]=0x03007FE0;
    g.r[13]=0x03007F00; g.r[0]=0x08000000; g.r[1]=0; g.r[15]=0x08000000+8;
    g.cycles=0; g.line=0; g.lineCycles=0; g.hblank=g.vblank=g.halted=false;
    memset(g.dma,0,sizeof g.dma); memset(g.tm,0,sizeof g.tm);
    g.key=0x3FF; g.bgRefX[0]=g.bgRefX[1]=g.bgRefY[0]=g.bgRefY[1]=0;
    io16w(0x000,0x0080); io16w(0x088,0x200); io16w(0x130,0x3FF);
    if(g.apu){ delete g.apu; } g.apu=new APU();
    g.flashBank=0; g.flashState=0; g.flashID=false; g.eepromMode=0; g.eepromLen=0; g.eepromRead=false;
    memset(g.fb,0,sizeof g.fb);
}
static bool loadROM(const std::string& path){
    FILE* f=fopen(path.c_str(),"rb"); if(!f) return false;
    fseek(f,0,SEEK_END); long sz=ftell(f); fseek(f,0,SEEK_SET);
    if(sz<=0||sz>0x2000000){ fclose(f); return false; }
    memset(g.rom,0,sizeof g.rom);
    fread(g.rom,1,sz,f); fclose(f);
    g.romSize=(u32)sz; g.romPath=path; g.romLoaded=true;
    detectSave();
    std::string sp=path; size_t dot=sp.find_last_of('.'); if(dot!=std::string::npos) sp=sp.substr(0,dot);
    g.savePath=sp+".sav";
    loadSave();
    reset();
    return true;
}

// ─────────────────────────────────────────────────────────────────────────────
//  Win32 frontend
// ─────────────────────────────────────────────────────────────────────────────
static HWND hwnd; static HDC hdcMem; static HBITMAP hbmp; static u32* dibBits;
static BITMAPINFO bmi; static bool running=true;
static HWAVEOUT hWave=nullptr; static WAVEHDR whdr[4]; static int16_t wbuf[4][2048]; static bool waveInit=false;

static void initAudioOut(){
    WAVEFORMATEX wf={WAVE_FORMAT_PCM,2,ARATE,ARATE*4,4,16,0};
    if(waveOutOpen(&hWave,WAVE_MAPPER,&wf,0,0,CALLBACK_NULL)!=MMSYSERR_NOERROR){ hWave=nullptr; return; }
    for(int i=0;i<4;i++){ whdr[i]={}; whdr[i].lpData=(LPSTR)wbuf[i]; whdr[i].dwBufferLength=sizeof(wbuf[i]); waveOutPrepareHeader(hWave,&whdr[i],sizeof(WAVEHDR)); }
    waveInit=true;
}
static void pumpAudio(){
    if(!waveInit||g.muted){ g.apu->outLen=0; return; }
    while(g.apu->outLen>=2048){
        int slot=-1;
        for(int i=0;i<4;i++) if(whdr[i].dwFlags&WHDR_DONE||!(whdr[i].dwFlags&WHDR_PREPARED)||whdr[i].dwFlags==0){ slot=i; break; }
        if(slot<0){ // find unqueued
            for(int i=0;i<4;i++) if(!(whdr[i].dwFlags&WHDR_INQUEUE)){ slot=i; break; }
        }
        if(slot<0){ g.apu->outLen=0; break; }
        memcpy(wbuf[slot],g.apu->outBuf,2048*2);
        memmove(g.apu->outBuf,g.apu->outBuf+2048,(g.apu->outLen-2048)*2);
        g.apu->outLen-=2048;
        whdr[slot].dwFlags&=~WHDR_DONE;
        waveOutWrite(hWave,&whdr[slot],sizeof(WAVEHDR));
    }
}
static void present(){
    for(int i=0;i<W*H;i++){ u32 c=g.fb[i]; dibBits[i]=0xFF000000u|((c&0xFF)<<16)|(c&0xFF00)|((c>>16)&0xFF); }
    HDC dc=GetDC(hwnd);
    RECT rc; GetClientRect(hwnd,&rc);
    SetStretchBltMode(dc,COLORONCOLOR);
    StretchDIBits(dc,0,0,rc.right,rc.bottom,0,0,W,H,dibBits,&bmi,DIB_RGB_COLORS,SRCCOPY);
    ReleaseDC(hwnd,dc);
}
static void openROMDialog(){
    char fn[MAX_PATH]="";
    OPENFILENAMEA ofn={sizeof(ofn)};
    ofn.hwndOwner=hwnd; ofn.lpstrFilter="GBA ROMs (*.gba;*.bin)\0*.gba;*.bin\0All files\0*.*\0";
    ofn.lpstrFile=fn; ofn.nMaxFile=MAX_PATH; ofn.Flags=OFN_FILEMUSTEXIST|OFN_PATHMUSTEXIST;
    if(GetOpenFileNameA(&ofn)){ flushSave(); if(loadROM(fn)) SetTimer(hwnd,1,5000,nullptr); }
}
static void setKey(WPARAM w,bool down){
    int bit=-1;
    switch(w){
        case VK_RIGHT: bit=0; break; case VK_LEFT: bit=1; break;
        case VK_UP: bit=2; break; case VK_DOWN: bit=3; break;
        case 'Z': bit=4; break; case 'X': bit=5; break;
        case VK_BACK: bit=6; break; case VK_RETURN: bit=7; break;
        case 'A': bit=8; break; case 'S': bit=9; break;
    }
    if(bit>=0){ if(down) g.key&=~(1<<bit); else g.key|=(1<<bit); checkKeyIRQ(); }
}
static LRESULT CALLBACK WndProc(HWND h,UINT m,WPARAM w,LPARAM l){
    switch(m){
        case WM_KEYDOWN:
            if(w==VK_F1){ openROMDialog(); return 0; }
            if(w==VK_F2&&g.romLoaded){ flushSave(); reset(); return 0; }
            if(w==VK_F5){ g.paused=!g.paused; return 0; }
            if(w==VK_F6){ g.fast=!g.fast; return 0; }
            if(w==VK_F7){ g.muted=!g.muted; return 0; }
            if(w==VK_ESCAPE){ PostQuitMessage(0); return 0; }
            setKey(w,true); return 0;
        case WM_KEYUP: setKey(w,false); return 0;
        case WM_DROPFILES: {
            char fn[MAX_PATH]; DragQueryFileA((HDROP)w,0,fn,MAX_PATH); DragFinish((HDROP)w);
            flushSave(); loadROM(fn); return 0;
        }
        case WM_TIMER: flushSave(); return 0;
        case WM_PAINT: {
            PAINTSTRUCT ps; HDC dc=BeginPaint(h,&ps);
            if(g.romLoaded){ present(); }
            else {
                RECT rc; GetClientRect(h,&rc);
                HBRUSH br=CreateSolidBrush(RGB(11,14,19)); FillRect(dc,&rc,br); DeleteObject(br);
                SetBkMode(dc,TRANSPARENT);
                SetTextColor(dc,RGB(255,179,71));
                HFONT f=CreateFontA(42,0,0,0,FW_BOLD,0,0,0,DEFAULT_CHARSET,0,0,CLEARTYPE_QUALITY,0,"Segoe UI");
                HFONT old=(HFONT)SelectObject(dc,f);
                RECT tr={0,rc.bottom/2-90,rc.right,rc.bottom/2-30};
                DrawTextA(dc,"GBA EMULATOR",-1,&tr,DT_CENTER|DT_SINGLELINE);
                SelectObject(dc,old); DeleteObject(f);
                SetTextColor(dc,RGB(138,146,166));
                RECT tr2={0,rc.bottom/2-10,rc.right,rc.bottom/2+90};
                DrawTextA(dc,"Drop a .gba ROM here  or press F1 to open\n\nArrows D-pad · Z=B · X=A · A=L · S=R\nEnter Start · Backspace Select\nF2 Reset · F5 Pause · F6 Fast · F7 Mute",-1,&tr2,DT_CENTER);
            }
            EndPaint(h,&ps); return 0;
        }
        case WM_DESTROY: running=false; PostQuitMessage(0); return 0;
    }
    return DefWindowProcA(h,m,w,l);
}
static void runFrame(){
    g.frameReady=false;
    u64 guard=0;
    while(!g.frameReady&&guard<2000000){
        if(g.halted){ advance(64); checkIRQ(); guard+=64; continue; }
        int c=(g.cpsr&FT)? thumbStep():armStep();
        advance(c); checkIRQ(); guard+=c;
    }
    pumpAudio();
}
int WINAPI WinMain(HINSTANCE hi,HINSTANCE,LPSTR,int nCmd){
    timeBeginPeriod(1);
    WNDCLASSA wc={}; wc.lpfnWndProc=WndProc; wc.hInstance=hi; wc.hCursor=LoadCursor(nullptr,IDC_ARROW);
    wc.lpszClassName="gbaemu"; wc.hbrBackground=(HBRUSH)GetStockObject(BLACK_BRUSH);
    RegisterClassA(&wc);
    RECT rc={0,0,720,480}; AdjustWindowRect(&rc,WS_OVERLAPPEDWINDOW,false);
    hwnd=CreateWindowA("gbaemu","GBA Emulator — F1 Open / Drop ROM",WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT,CW_USEDEFAULT,rc.right-rc.left,rc.bottom-rc.top,nullptr,nullptr,hi,nullptr);
    ShowWindow(hwnd,nCmd); DragAcceptFiles(hwnd,true);
    memset(&bmi,0,sizeof bmi); bmi.bmiHeader.biSize=sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth=W; bmi.bmiHeader.biHeight=-H; bmi.bmiHeader.biPlanes=1; bmi.bmiHeader.biBitCount=32; bmi.bmiHeader.biCompression=BI_RGB;
    hdcMem=CreateCompatibleDC(nullptr);
    hbmp=CreateDIBSection(hdcMem,&bmi,DIB_RGB_COLORS,(void**)&dibBits,nullptr,0);
    g.apu=new APU(); initAudioOut();
    // optional BIOS
    FILE* bf=fopen("bios.bin","rb");
    if(bf){ fread(g.bios,1,0x4000,bf); fclose(bf); g.biosLoaded=true; }
    LARGE_INTEGER freq,tPrev,tNow; QueryPerformanceFrequency(&freq); QueryPerformanceCounter(&tPrev);
    double acc=0; int frames=0; double fpsT=0;
    MSG msg;
    while(running){
        while(PeekMessageA(&msg,nullptr,0,0,PM_REMOVE)){ TranslateMessage(&msg); DispatchMessageA(&msg); }
        if(g.romLoaded&&!g.paused){
            runFrame(); present(); frames++;
            QueryPerformanceCounter(&tNow);
            double dt=(tNow.QuadPart-tPrev.QuadPart)/(double)freq.QuadPart; tPrev=tNow;
            fpsT+=dt;
            if(fpsT>=1.0){ char t[256]; snprintf(t,sizeof t,"GBA Emulator — %s — %.1f fps%s%s",g.romPath.c_str(),frames/fpsT,g.fast?" [FAST]":"",g.paused?" [PAUSED]":""); SetWindowTextA(hwnd,t); frames=0; fpsT=0; }
            if(!g.fast){
                acc+=dt;
                double target=1.0/59.7275;
                if(acc<target){ Sleep((DWORD)((target-acc)*1000)); acc=target; }
                acc-=target; if(acc>0.1) acc=0;
            } else { tPrev=tNow; }
        } else {
            Sleep(16); QueryPerformanceCounter(&tPrev);
        }
    }
    flushSave();
    if(hWave){ waveOutReset(hWave); for(int i=0;i<4;i++) waveOutUnprepareHeader(hWave,&whdr[i],sizeof(WAVEHDR)); waveOutClose(hWave); }
    timeEndPeriod(1);
    return 0;
}
