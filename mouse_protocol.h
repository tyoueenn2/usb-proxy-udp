#pragma once
#include <cstdint>
#include <cstring>
#include <map>
#include <optional>
#include <vector>
#include <algorithm>
struct MouseCommand { int x=0,y=0,wheel=0,pan=0; uint8_t buttons=0; };
struct HidField {
    int offset=0, bits=0, minimum=0, maximum=0;
    // Descriptor validation limits fields to 16 bits. Touch only the one
    // to three bytes occupied by the field, including at the end of a report.
    int get(const uint8_t* p) const {
        if (!bits) return 0;
        p += offset / 8;
        const int shift = offset % 8;
        uint32_t word = p[0];
        if (shift + bits > 8) word |= uint32_t(p[1]) << 8;
        if (shift + bits > 16) word |= uint32_t(p[2]) << 16;
        const uint32_t range = 1u << bits;
        const auto value = (word >> shift) & (range - 1);
        return minimum < 0 && (value & (range >> 1)) ? int(value) - int(range) : int(value);
    }
    bool put(uint8_t* p, int value) const {
        if (!bits) return value == 0;
        if (value < minimum || value > maximum) return false;
        p += offset / 8;
        const int shift = offset % 8;
        const uint32_t mask = ((1u << bits) - 1) << shift;
        const uint32_t data = (uint32_t(value) << shift) & mask;
        p[0] = uint8_t((p[0] & ~mask) | data);
        if (shift + bits > 8)
            p[1] = uint8_t((p[1] & ~(mask >> 8)) | (data >> 8));
        if (shift + bits > 16)
            p[2] = uint8_t((p[2] & ~(mask >> 16)) | (data >> 16));
        return true;
    }
};
struct MouseProfile {
    int id=0, size=0;
    HidField x,y,wheel,pan;
    std::map<int,HidField> buttons;
    std::vector<HidField> relative;
    bool matches(const uint8_t* p,unsigned n) const {return n==unsigned(size) && (!id || p[0]==id);}
    uint8_t button_mask(const uint8_t* p) const {
        uint8_t v=0; for(auto& b:buttons) if(b.second.get(p)) v|=1u<<(b.first-1); return v;
    }
    void put_buttons(uint8_t* p,uint8_t mask) const {
        for(auto& b:buttons) b.second.put(p,(mask>>(b.first-1))&1);
    }
    bool encode(const MouseCommand& c,uint8_t* p) const {
        for(auto& f:relative) f.put(p,0);
        put_buttons(p,c.buttons);
        return x.put(p,c.x)&&y.put(p,c.y)&&wheel.put(p,c.wheel)&&pan.put(p,c.pan);
    }
};
// HID short items, global push/pop, report IDs, usage ranges, and nested collections.
// Only relative X/Y in a Mouse application collection are injectable.
inline std::vector<MouseProfile> parse_mouse_descriptor(const uint8_t* p,size_t n) {
    struct Global {int page=0,size=0,count=0,id=0,min=0,max=0;};
    Global g; std::vector<Global> stack; std::vector<bool> collections;
    std::map<int,MouseProfile> profiles; std::map<int,int> offsets;
    std::map<int,bool> shared_report;
    std::vector<uint32_t> usages; uint32_t umin=0,umax=0; bool range=false;
    for(size_t pos=0;pos<n;) {
        uint8_t prefix=p[pos++]; if(prefix==0xfe) return {};
        int len=prefix&3; if(len==3)len=4; if(pos+len>n)return {};
        uint32_t v=0; for(int i=0;i<len;++i)v|=uint32_t(p[pos++])<<(8*i);
        int sv=int(v); if(len && len<4 && (v&(1u<<(len*8-1))))sv=int(v)-int(1u<<(len*8));
        int type=(prefix>>2)&3,tag=prefix>>4;
        if(type==1) {
            switch(tag) {
            case 0:g.page=int(v);break; case 1:g.min=sv;break;
            case 2:g.max=g.min<0?sv:int(v);break; case 7:g.size=int(v);break;
            case 8:if(!v||v>255)return {};g.id=int(v);break;
            case 9:g.count=int(v);break;
            case 10:stack.push_back(g);break;
            case 11:if(stack.empty())return {};g=stack.back();stack.pop_back();break;
            } continue;
        }
        if(type==2) {
            uint32_t u=len==4?v:(uint32_t(g.page)<<16)|v;
            if(tag==0)usages.push_back(u);
            if(tag==1){umin=u;range=true;} if(tag==2)umax=u;
            continue;
        }
        if(type!=0)continue;
        if(tag==10) {
            bool mouse=v==1 ? (!usages.empty() && usages[0]==0x10002) :
                (!collections.empty()&&collections.back());
            collections.push_back(mouse);
        } else if(tag==12) {
            if(collections.empty())return {};
            collections.pop_back();
        } else if(tag==8) {
            if(g.size<0||g.size>32||g.count<0||g.count>4096)return {};
            int& off=offsets[g.id]; if(!off&&g.id)off=8;
            if(off+int64_t(g.size)*g.count>32768)return {};
            auto& r=profiles[g.id];r.id=g.id;
            bool mouse=!collections.empty()&&collections.back();
            if(!mouse && !(v&1))shared_report[g.id]=true;
            if(mouse && !(v&1) && (v&4) &&
               (!(v&2)||g.size<1||g.size>16||g.min>0||g.max<0||g.min>=g.max))return {};
            for(int i=0;i<g.count;++i) {
                uint32_t u=i<int(usages.size())?usages[i]:
                    (range&&umin+unsigned(i)<=umax?umin+i:0);
                HidField f{off+i*g.size,g.size,g.min,g.max};
                if(mouse && !(v&1) && (v&2) && g.size>0 && g.size<=16 &&
                   g.min<=0 && g.max>=0 && g.min<g.max) {
                    int lower=g.min<0?-(1<<(g.size-1)):0;
                    int upper=g.min<0?(1<<(g.size-1))-1:(1<<g.size)-1;
                    if(g.min<lower||g.max>upper)return {};
                    if(v&4)r.relative.push_back(f);
                    if(u==0x10030 && (v&4)){if(r.x.bits)return {};r.x=f;}
                    if(u==0x10031 && (v&4)){if(r.y.bits)return {};r.y=f;}
                    if(u==0x10038 && (v&4))r.wheel=f;
                    if(u==0xc0238 && (v&4))r.pan=f;
                    if((u>>16)==9 && (u&65535)>=1 && (u&65535)<=8 && g.size==1)
                        r.buttons[u&65535]=f;
                }
            }
            off+=g.size*g.count;r.size=(off+7)/8;
        }
        usages.clear();range=false;umin=umax=0;
    }
    if(!collections.empty()||!stack.empty())return {};
    std::vector<MouseProfile> result;
    for(auto& p:profiles) if(!shared_report[p.first]&&p.second.x.bits&&p.second.y.bits&&!p.second.buttons.empty())result.push_back(p.second);
    return result;
}
// Validate the complete command against the report budget and return the
// first report. Each axis advances independently, so the slowest axis
// determines how many reports are needed.
inline std::optional<MouseCommand> first_mouse_report(const MouseProfile& profile, const MouseCommand& command) {
    uint8_t supported = 0;
    for (const auto& button : profile.buttons)
        supported |= uint8_t(1u << (button.first - 1));
    if (command.buttons & ~supported)
        return std::nullopt;

    constexpr int max_reports = 32;
    auto take = [&](const HidField& field, int delta, int& value) {
        if (!field.bits)
            return delta == 0;
        if (delta < int64_t(field.minimum) * max_reports || delta > int64_t(field.maximum) * max_reports)
            return false;
        value = std::clamp(delta, field.minimum, field.maximum);
        return true;
    };
    MouseCommand report;
    report.buttons = command.buttons;
    if (!take(profile.x, command.x, report.x) || !take(profile.y, command.y, report.y) ||
        !take(profile.wheel, command.wheel, report.wheel) || !take(profile.pan, command.pan, report.pan))
        return std::nullopt;
    return report;
}
inline uint32_t read_be32(const uint8_t* p){return uint32_t(p[0])<<24|uint32_t(p[1])<<16|uint32_t(p[2])<<8|p[3];}
inline int read_i16(const uint8_t* p){unsigned n=unsigned(p[0])*256+p[1];return n<32768?int(n):int(n)-65536;}
inline bool sequence_newer(uint32_t a,uint32_t b){uint32_t d=a-b;return d&&d<0x80000000u;}
