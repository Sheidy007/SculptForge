// SPDX-License-Identifier: GPL-3.0-or-later
package org.sculptforge.app;

import android.content.Context;
import java.io.*;
import java.net.*;
import java.security.MessageDigest;
import java.util.Locale;

/** Download only pinned public weights. Photo bytes never enter this class. */
final class MiniWeights {
    private static final String BASE = "https://huggingface.co/creador/hunyuan3d-2mini-turbo-onnx/resolve/a7ba7383016f58d2552876244864bf5a91700eb9/";
    private static final String[][] FILES = {
        {"LICENSE","17828","e5e6e2041e18326d82cd105a1b9404e36db55263dd9d42d4989f917c2501b67b"},
        {"NOTICE","32064","7b7ace3714c188b7a27e20edbcceaaac836540bbb63759a37039e5624c8f6bbc"},
        {"u2netp.onnx","4574861","309c8469258dda742793dce0ebea8e6dd393174f89934733ecc8b14c76f4ddd8",
            "https://github.com/danielgatis/rembg/releases/download/v0.0.0/u2netp.onnx"},
        {"vae_query.onnx","2167151","22c85052811c07ebac315b55a2c94a767723105767ed257832167d1a5838f310"},
        {"vae_kv.onnx","405541775","e508ca1b332394f0c996fd0157f4f0b4a4f76178e8fcbaa13e3e4a51b9de217e"},
        {"dit_turbo.onnx","1122074487","c86df6cba75bb91874d521004a650d3d5ac7ce6b2406955e62ca6d54a9b6be7a"},
        {"dinov2_giant_1022_int8.onnx","1223988105","8429fb4bde0bccf4ed87429cd457f18993bcbc88a090512ea93192c8931c0de2"}
    };
    private static volatile String state = "";
    private static volatile boolean running, stop;
    private static boolean valid(File file,String[] spec) throws Exception {
        if (!file.isFile() || file.length()!=Long.parseLong(spec[1])) return false;
        MessageDigest digest = MessageDigest.getInstance("SHA-256");
        byte[] buf = new byte[262144];
        try(InputStream in = new FileInputStream(file)){
            for(int n;(n=in.read(buf))!=-1;) digest.update(buf,0,n);
        }
        return spec[2].equals(String.format(Locale.ROOT,"%064x",new java.math.BigInteger(1,digest.digest())));
    }
    private static void fetch(File file,String[] spec) throws Exception {
        long total=Long.parseLong(spec[1]);
        File part=new File(file+".part");
        if(part.length()>=total && !valid(part,spec) && !part.delete())throw new IOException("Invalid partial file");
        if(part.length()<total){
            if(file.getParentFile().getUsableSpace()<total-part.length()+67108864)throw new IOException("Not enough storage");
            URL url=new URL(spec.length==4 ? spec[3] : BASE+spec[0]);
            HttpURLConnection c=(HttpURLConnection)url.openConnection();
            try{
                c.setConnectTimeout(20000);
                c.setReadTimeout(35000);
                c.setRequestProperty("Accept-Encoding","identity");
                long offset=part.length();
                if(offset>0)c.setRequestProperty("Range","bytes="+offset+"-");
                int code=c.getResponseCode();
                if(code!=200 && code!=206)throw new IOException("HTTP "+code);
                if(code==206 && !String.valueOf(c.getHeaderField("Content-Range")).startsWith("bytes "+offset+"-"))
                    throw new IOException("Range mismatch");
                long count=code==206?offset:0;
                byte[] buf=new byte[131072];
                try(InputStream in=c.getInputStream();OutputStream out=new FileOutputStream(part,code==206)){
                    for(int n;(n=in.read(buf))!=-1;){
                        if(stop)throw new InterruptedIOException();
                        count+=n;
                        if(count>total)throw new IOException("Unexpected file size");
                        out.write(buf,0,n);
                        state=spec[0]+" "+count*100/total+"%";
                    }
                }
            } finally { c.disconnect(); }
        }
        if(!valid(part,spec))throw new IOException("Incomplete file or SHA-256 mismatch");
        if(!part.renameTo(file))throw new IOException("Cannot publish weights");
    }
    static synchronized String action(Context context,int op) {
        if(op==0)return state;
        if(op==2){stop=true;return state;}
        if(running)return op==3?"Busy":state;
        File base=context.getExternalFilesDir(null);
        if(base==null)return "Storage unavailable";
        File dir=new File(base,"HunyuanMini");
        if(op==3){
            try{
                for(String[] spec:FILES)if(!valid(new File(dir,spec[0]),spec))return "Check / download models: "+spec[0];
                return dir.getAbsolutePath();
            }catch(Exception e){return "Weight validation failed";}
        }
        if(op!=1)return "";
        stop=false;
        running=true;
        state="Checking files...";
        new Thread(()->{
            try{
                if(!dir.isDirectory()&&!dir.mkdirs())throw new IOException("Storage unavailable");
                for(String[] spec:FILES){
                    if(stop)throw new InterruptedIOException();
                    state="SHA-256 "+spec[0];
                    File file=new File(dir,spec[0]);
                    if(!valid(file,spec))fetch(file,spec);
                }
                state="Ready";
            }catch(Exception e){state=stop?"Paused":("Retry download ("+e.getClass().getSimpleName()+")");}
            finally{running=false;}
        },"MiniWeights").start();
        return state;
    }
}
