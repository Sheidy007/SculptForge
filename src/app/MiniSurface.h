// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "core/Mesh.h"
#include <algorithm>
#include <stdexcept>
#include <unordered_map>

namespace sf::mini {
// Marching tetrahedra. All neighbouring cubes share a consistent diagonal.
// Cache intersections by grid edge so seams share vertices.
inline Mesh surface(std::vector<float> f,int n) {
    if(n<3||n>129||f.size()!=size_t(n*n*n))throw std::runtime_error("Bad occupancy grid");
    Mesh mesh;
    std::unordered_map<uint64_t,uint32_t> ids;
    auto point=[=](int i){return glm::vec3(i%n,(i/n)%n,i/(n*n))*(2.02f/(n-1))-1.01f;};
    for(int i=0;i<n*n*n;i++){
        int x=i%n,y=(i/n)%n,z=i/(n*n);
        if(!x||!y||!z||x==n-1||y==n-1||z==n-1)f[i]=-1;
    }
    auto edge=[&](int a,int b){
        if(a>b)std::swap(a,b);
        auto [it,created]=ids.try_emplace((uint64_t(a)<<32)|uint32_t(b),uint32_t(mesh.positions.size()));
        if(created)mesh.positions.push_back(glm::mix(point(a),point(b),std::clamp(f[a]/(f[a]-f[b]),.001f,.999f)));
        return it->second;
    };
    auto face=[&](uint32_t a,uint32_t b,uint32_t c,glm::vec3 out){
        auto& p=mesh.positions;
        if(glm::dot(glm::cross(p[b]-p[a],p[c]-p[a]),out)<0)std::swap(b,c);
        mesh.triangles.emplace_back(a,b,c);
    };
    int stride[]={1,n,n*n};
    for(int z=0;z<n-1;z++)for(int y=0;y<n-1;y++)for(int x=0;x<n-1;x++){
        int i=x+y*n+z*n*n;
        for(int a:stride)for(int b:stride)if(a!=b){
            int pos[4],neg[4],p=0,q=0;
            for(int v:{i,i+a,i+a+b,i+1+n+n*n}){
                if(f[v]>0)pos[p++]=v;else neg[q++]=v;
            }
            if(!p||!q)continue;
            auto out=point(neg[0])-point(pos[0]);
            if(p==2){
                auto r=edge(pos[0],neg[0]),s=edge(pos[1],neg[0]),t=edge(pos[1],neg[1]),u=edge(pos[0],neg[1]);
                face(r,s,t,out);face(r,t,u,out);
            }else{
                int root=p==1?pos[0]:neg[0];
                int* v=p==1?neg:pos;
                face(edge(root,v[0]),edge(root,v[1]),edge(root,v[2]),out);
            }
        }
    }
    if(mesh.triangles.empty())throw std::runtime_error("No surface found");
    mesh.rebuildTopology();
    mesh.recomputeAllNormals();
    return mesh;
}
}
