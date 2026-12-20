// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "app/MiniModels.h"
#include "app/MiniInference.h"
#include "app/MiniSurface.h"
#include "core/SculptForms.h"
#include "core/Image.h"
#include "ai/AiCommands.h"
#include "ai/ImageTo3DService.h"
#include <fstream>

namespace sf::mini {
inline void checkMemory() {
    std::ifstream mem("/proc/meminfo");
    std::string key;
    while(mem>>key) {
        if(key=="MemAvailable:"){
            long kb=0;
            if(mem>>kb && kb<3000000)throw std::runtime_error("Free 3 GB of memory for Hunyuan Mini");
            break;
        }
        std::getline(mem,key);
    }
}

inline std::vector<float> prepareImage(Engine& engine,Image img) {
    if(img.transparentFraction()<.01f) {
        auto mask=engine.load("u2netp");
        constexpr int n=320;
        std::vector<float> rgb(3*n*n);
        constexpr float mean[]={.485f,.456f,.406f}, sd[]={.229f,.224f,.225f};
        for(int y=0;y<n;++y)for(int x=0;x<n;++x)
            for(int c=0;c<3;++c)
                rgb[c*n*n+y*n+x]=(img.rgba[4*(y*img.height/n*img.width+x*img.width/n)+c]/255.f-mean[c])/sd[c];
        auto input=engine.tensor(rgb.data(),rgb.size(),{1,3,n,n});
        Ort::AllocatorWithDefaultOptions alloc;
        auto from=mask.GetInputNameAllocated(0,alloc), to=mask.GetOutputNameAllocated(0,alloc);
        auto values=engine.run(mask,{from.get()},&input,{to.get()});
        if(values[0].GetTensorTypeAndShapeInfo().GetElementCount()!=n*n)throw std::runtime_error("Bad segmentation");
        auto a=values[0].GetTensorData<float>();
        for(int y=0;y<img.height;y++)for(int x=0;x<img.width;x++){
            float v=a[(y*n/img.height)*n+x*n/img.width];
            img.rgba[(y*img.width+x)*4+3]=v>.5f?255:0;
        }
        if(img.transparentFraction()>.999f)throw std::runtime_error("No subject found. Try a cutout PNG");
    }
    auto framed=img.framedSubject(.09f,true);
    if(framed.empty()||framed.transparentFraction()>.999f)throw std::runtime_error("Empty subject");
    constexpr int n=MobileEncoder::pixels;
    std::vector<float> pixels(3*n*n);
    for(int y=0;y<n;y++)for(int x=0;x<n;x++){
        auto b=framed.rgba.data()+4*((y*framed.height/n)*framed.width+x*framed.width/n);
        for(int c=0;c<3;c++)pixels[c*n*n+y*n+x]=1-(1-b[c]/255.f)*(b[3]/255.f);
    }
    return pixels;
}
inline void prepareJob(const Args& args,ai::GenerateJob& job) {
    auto mesh=std::make_shared<Mesh>();
    job.work=[mesh,path=argString(args,"path"),detail=argBool(args,"detail",false)](ai::GenerationProgress* p){
        auto report=[p](std::string s){
            if(p->cancel)throw std::runtime_error("Cancelled");
            p->setStatus(std::move(s));
        };
        report("Checking Hunyuan Mini weights");
        auto dir=weights(3);
        if(!dir.starts_with("/"))throw std::runtime_error(dir);
        checkMemory();
        Image photo;
        std::string why;
        if(!Image::load(path,photo,why))throw std::runtime_error(why);
        Engine engine(dir,report);
        auto input=prepareImage(engine,photo.downscaled(1536));
        photo={};
        int side=detail?81:49;
        auto field=engine.generate(std::move(input),detail?3072:1024,side,42);
        report("Creating mesh");
        *mesh=surface(std::move(field),side);
        report("Ready");
        return ai::GeneratorResult{true,{},{}};
    };
    job.finish=[mesh](Document& doc,ai::GeneratorResult& result)->CommandResult{
        if(!result.ok)return {false,result.error};
        return forms::add(doc,std::move(*mesh),"Hunyuan Mini");
    };
}
}
