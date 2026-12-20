// SPDX-License-Identifier: GPL-3.0-or-later
// Powered by Tencent Hunyuan. In-memory adaptation of the pinned a7ba738
// DINO graph to a 37x37 patch grid. The downloaded file stays unchanged.
#pragma once
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstring>
#include <cmath>
#include <stdexcept>
#include <vector>
namespace sf::mini {
struct MobileEncoder {
    static constexpr int grid=37, pixels=grid*14, tokens=grid*grid+1;
    static constexpr size_t bytes=1223988105, skip=(5330-tokens)*3072;
    unsigned char* data=nullptr;
    MobileEncoder(const MobileEncoder&)=delete;
    MobileEncoder()=default;
    ~MobileEncoder(){if(data)munmap(data,bytes);}
    void prepare(const std::string& file){
        int fd=open(file.c_str(),O_RDONLY|O_CLOEXEC);
        struct stat info{};
        if(fd<0)throw std::runtime_error("Missing DINO model");
        void* map=MAP_FAILED;
        if(!fstat(fd,&info)&&info.st_size==bytes)
            map=mmap(nullptr,bytes,PROT_READ|PROT_WRITE,MAP_PRIVATE,fd,0);
        close(fd);
        if(map==MAP_FAILED)throw std::runtime_error("Cannot map DINO weights");
        data=static_cast<unsigned char*>(map);
        // Only the exact SHA-256 verified export is supported. Resample the
        // positional embedding, keeping its class token and all learned layers.
        constexpr int raw=499143;
        if(memcmp(data+raw-5,"\x4a\x80\xb0\xe7\x07",5)||memcmp(data+bytes-3954,"image",5))
            throw std::runtime_error("Unexpected encoder revision");
        std::vector<_Float16> pos(5330*1536);
        memcpy(pos.data(),data+raw,pos.size()*2);
        memmove(data+skip,data,raw);
        auto p=data+skip;
        auto var=[&](int i,unsigned x){
            while(x>=128){p[i++]=128|(x&127);x>>=7;}
            p[i]=x;
        };
        var(20,1223988082-25-skip);
        var(499096,16872905-499100-skip);
        var(499103,tokens);
        var(499139,tokens*3072);
        int count=0;
        for(int i=25;i<=495915-8;++i){
            int64_t v;memcpy(&v,p+i,8);
            if(v==5330){v=tokens;memcpy(p+i,&v,8);++count;}
        }
        if(count!=200)throw std::runtime_error("Unexpected DINO shape constants");
        auto end=bytes-3958-skip;
        var(end+28,pixels);var(end+33,pixels);
        for(size_t i=end+35;i<bytes-skip-2;++i)
            if(!memcmp(p+i,"\x08\xd2\x29",3))var(i+1,tokens);
        memcpy(p+raw,pos.data(),3072);
        for(int y=0;y<grid;y++)for(int x=0;x<grid;x++){
            float u=(x+.5f)*73/grid-.5f,v=(y+.5f)*73/grid-.5f;
            int a=int(u),b=int(v);
            u-=a;v-=b;
            _Float16 row[1536];
            for(int i=0;i<1536;i++){
                auto sample=[&](int dx,int dy){return float(pos[((b+dy)*73+a+dx+1)*1536+i]);};
                row[i]=(1-v)*((1-u)*sample(0,0)+u*sample(1,0))+v*((1-u)*sample(0,1)+u*sample(1,1));
            }
            memcpy(p+raw+3072*(y*grid+x+1),row,sizeof(row));
        }
    }
};
}
