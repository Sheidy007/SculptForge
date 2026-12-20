// SPDX-License-Identifier: GPL-3.0-or-later
// Powered by Tencent Hunyuan. I/O contract of creador/hunyuan3d-2mini-turbo-onnx.
#pragma once
#include <onnxruntime_cxx_api.h>
#include "app/MiniEncoder.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace sf::mini {
using Report = std::function<void(std::string)>;
struct Engine {
    Ort::Env env{ORT_LOGGING_LEVEL_ERROR,"SculptForge"};
    Ort::SessionOptions opts;
    Ort::MemoryInfo cpu = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    std::string root;
    Report report;
    Engine(std::string dir, Report log) : root(std::move(dir)), report(std::move(log)) {
        opts.SetIntraOpNumThreads(4);
        opts.DisableCpuMemArena();
        opts.DisableMemPattern();
        opts.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_DISABLE_ALL);
        opts.AddConfigEntry("session.disable_prepacking","1");
        opts.AddConfigEntry("session.intra_op.allow_spinning","0");
    }
    Ort::Session load(std::string name) {
        report(name);
        return Ort::Session(env,(root+"/"+name+".onnx").c_str(),opts);
    }
    Ort::Value tensor(float* data, size_t n, std::initializer_list<int64_t> shape) {
        return Ort::Value::CreateTensor<float>(cpu,data,n,shape.begin(),shape.size());
    }
    std::vector<Ort::Value> run(Ort::Session& session, std::initializer_list<const char*> names,
                                 Ort::Value* inputs, std::initializer_list<const char*> outputs) {
        return session.Run(Ort::RunOptions{nullptr},names.begin(),inputs,names.size(),outputs.begin(),outputs.size());
    }
    std::vector<float> generate(std::vector<float> pixels,int L,int side,int seed) {
        Ort::Value cond{nullptr};
        {
            report("DINO 518"); MobileEncoder m; m.prepare(root+"/dinov2_giant_1022_int8.onnx");
            Ort::Session encoder(env,m.data+m.skip,m.bytes-m.skip,opts);
            auto image=tensor(pixels.data(),pixels.size(),{1,3,518,518});
            cond=std::move(run(encoder,{"image"},&image,{"cond"})[0]);
        }
        std::vector<float>().swap(pixels);
        std::mt19937 rng(seed);
        std::normal_distribution<float> normal;
        std::vector<float> x(L*64);
        for(auto& v:x)v=normal(rng);
        {
            auto dit=load("dit_turbo");
            float t=1, guidance=5;
            Ort::Value inputs[]={tensor(x.data(),x.size(),{1,L,64}),tensor(&t,1,{1}),std::move(cond),tensor(&guidance,1,{1})};
            for(float next : {799.f/999,599.f/999,399.f/999,199.f/999,0.f}) {
                report("DiT "+std::to_string(1+int((1-t)*5))+"/5");
                auto out=run(dit,{"x","t","cond","guidance"},inputs,{"v"});
                if(out[0].GetTensorTypeAndShapeInfo().GetElementCount()!=x.size())throw std::runtime_error("DiT shape");
                auto v=out[0].GetTensorData<float>();
                for(size_t i=0;i<x.size();++i){
                    x[i]+=(next-t)*v[i];
                    if(!std::isfinite(x[i])) throw std::runtime_error("Non-finite DiT output");
                }
                t=next;
            }
        }
        std::vector<Ort::Value> kv;
        {
            auto vae=load("vae_kv");
            auto input=tensor(x.data(),x.size(),{1,L,64});
            kv=run(vae,{"latents"},&input,{"k","v"});
        }
        auto query=load("vae_query");
        Ort::Value in[]={Ort::Value{nullptr},std::move(kv[0]),std::move(kv[1])};
        std::vector<float> field(side*side*side,-1.f);
        std::vector<float> coords;
        std::vector<int> ids;
        auto flush=[&]{
            if(ids.empty())return;
            in[0]=tensor(coords.data(),coords.size(),{1,int64_t(ids.size()),3});
            auto out=run(query,{"points","k","v"},in,{"logits"});
            if(out[0].GetTensorTypeAndShapeInfo().GetElementCount()!=ids.size())throw std::runtime_error("VAE shape");
            auto a=out[0].GetTensorData<float>();
            for(size_t i=0;i<ids.size();++i){
                if(!std::isfinite(a[i]))throw std::runtime_error("Non-finite VAE output");
                field[ids[i]]=a[i];
            }
            ids.clear();coords.clear();
        };
        // Coarse occupancy first. Refine a band around the zero surface to retain narrow features.
        auto at=[=](int i,int j,int k){return (k*side+j)*side+i;};
        std::vector<unsigned char> seen(field.size());
        for(int step=4;step>=1;step/=2){
            report("VAE grid "+std::to_string((side-1)/step));
            for(int k=0;k<side;k+=step)for(int j=0;j<side;j+=step)for(int i=0;i<side;i+=step){
                int id=at(i,j,k);
                if(seen[id])continue;
                seen[id]=1;
                if(step<4){
                    float low=1e30f,high=-1e30f;
                    for(int z:{k-k%(2*step),k+k%(2*step)})for(int y:{j-j%(2*step),j+j%(2*step)})
                    for(int u:{i-i%(2*step),i+i%(2*step)}){
                        float f=field[at(u,y,z)];
                        low=std::min(low,f);high=std::max(high,f);
                    }
                    if(low>0.2f || high< -0.45f){field[id]=(low+high)*.5f;continue;}
                }
                ids.push_back(id);
                for(int p:{i,j,k})coords.push_back(2.02f*p/(side-1)-1.01f);
                if(ids.size()==256){flush(); report("VAE "+std::to_string(k*100/side)+"%");}
            }
            flush();
        }
        return field;
    }
};
}
