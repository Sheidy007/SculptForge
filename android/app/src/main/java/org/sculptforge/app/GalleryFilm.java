// SPDX-License-Identifier: GPL-3.0-or-later
package org.sculptforge.app;

import android.content.*;
import android.graphics.*;
import android.media.*;
import android.net.Uri;
import android.os.*;
import android.provider.MediaStore;
import java.io.*;
import java.nio.ByteBuffer;
import java.util.zip.*;

// All input is private renderer output. No screen capture or gallery read permission.
final class GalleryFilm {
    private static final int SIDE=720;
    private static String activeId="", result="idle";
    private static boolean running;

    static synchronized String request(Context context,String id,int count,int seconds,int fps,boolean accepted,boolean archive) {
        if (Build.VERSION.SDK_INT<29) return "error: Requires Android 10";
        if (!id.matches("[0-9a-f]{32}")) return "error: Open a recorded project";
        if (seconds<0) return activeId.equals(id) ? result : "idle";
        if (running) return activeId.equals(id) ? result : "error: Another export is running";
        FilmTiming timing=new FilmTiming(count,seconds,fps);
        activeId=id;
        running=true;
        result="running 0/"+timing.frames;
        new Thread(()->{
            String answer;
            try {
                File folder=new File(context.getFilesDir(),"ProjectFilms/"+id);
                if(archive) answer=archive(context,folder,count);
                else {
                    int[] indices=new int[count];
                    int used=0;
                    for(int i=0;i<count;i++)
                        if(!accepted||!new File(folder,i+".skip").exists())indices[used++]=i;
                    if(used==0)throw new IOException("No accepted frames");
                    answer=publish(context,id,new FilmTiming(used,seconds,fps),indices);
                }
            }
            catch (Exception e) { answer="error: "+e.getClass().getSimpleName()+" "+e.getMessage(); }
            synchronized(GalleryFilm.class) { running=false; result=answer; }
        },"SculptForge-MP4").start();
        return result;
    }

    private static void entry(ZipOutputStream zip,File source,String dest) throws IOException {
        zip.putNextEntry(new ZipEntry(dest));
        try(InputStream input=new BufferedInputStream(new FileInputStream(source))){
            byte[] bytes=new byte[65536];
            int n;
            while((n=input.read(bytes))!=-1)zip.write(bytes,0,n);
        }
        zip.closeEntry();
    }

    private static String archive(Context context,File folder,int count) throws IOException {
        ContentResolver resolver=context.getContentResolver();
        ContentValues values=new ContentValues();
        String name="SculptForge-"+System.currentTimeMillis()+".zip";
        values.put(MediaStore.Downloads.DISPLAY_NAME,name);
        values.put(MediaStore.Downloads.MIME_TYPE,"application/zip");
        values.put(MediaStore.Downloads.RELATIVE_PATH,"Download/SculptForge");
        values.put(MediaStore.Downloads.IS_PENDING,1);
        Uri uri=resolver.insert(MediaStore.Downloads.EXTERNAL_CONTENT_URI,values);
        if(uri==null)throw new IOException("Cannot reserve archive");
        boolean done=false;
        File project=new File(folder,"export.sfproj");
        try {
            try(OutputStream output=resolver.openOutputStream(uri);
                ZipOutputStream zip=new ZipOutputStream(new BufferedOutputStream(output))){
                zip.setLevel(0);
                entry(zip,project,"project.sfproj");
                for(int i=0;i<count;i++){
                    String path="ProjectFilms/"+folder.getName()+"/"+i;
                    entry(zip,new File(folder,i+".jpg"),path+".jpg");
                    File skip=new File(folder,i+".skip");
                    if(skip.exists())entry(zip,skip,path+".skip");
                }
            }
            values.clear();
            values.put(MediaStore.Downloads.IS_PENDING,0);
            if(resolver.update(uri,values,null,null)!=1)throw new IOException("Archive publish failed");
            done=true;
            return "saved Download/SculptForge/"+name+" "+uri;
        } finally {
            if(!done)resolver.delete(uri,null,null);
            project.delete();
        }
    }

    private static String publish(Context context,String id,FilmTiming timing,int[] indices) throws Exception {
        ContentResolver resolver=context.getContentResolver();
        String name="SculptForge-"+System.currentTimeMillis()+".mp4";
        ContentValues values=new ContentValues();
        values.put(MediaStore.Video.Media.DISPLAY_NAME,name);
        values.put(MediaStore.Video.Media.MIME_TYPE,"video/mp4");
        values.put(MediaStore.Video.Media.RELATIVE_PATH,"Movies/SculptForge");
        values.put(MediaStore.Video.Media.IS_PENDING,1);
        Uri uri=resolver.insert(MediaStore.Video.Media.EXTERNAL_CONTENT_URI,values);
        if (uri==null) throw new IOException("Gallery insert failed");
        boolean done=false;
        try {
            File folder=new File(context.getFilesDir(),"ProjectFilms/"+id);
            try (ParcelFileDescriptor file=resolver.openFileDescriptor(uri,"rw")) {
                if (file==null) throw new IOException("Gallery file unavailable");
                encode(folder,file.getFileDescriptor(),timing,indices);
            }
            values.clear();
            values.put(MediaStore.Video.Media.IS_PENDING,0);
            if (resolver.update(uri,values,null,null)!=1) throw new IOException("Gallery publish failed");
            done=true;
            return "saved Movies/SculptForge/"+name+" "+uri+" frames="+timing.frames+" fps="+timing.fps;
        } finally {
            if (!done) resolver.delete(uri,null,null);
        }
    }

    private static void encode(File folder,FileDescriptor fd,FilmTiming t,int[] indices) throws Exception {
        MediaCodec codec=MediaCodec.createEncoderByType("video/avc");
        MediaMuxer mux=null;
        try {
            MediaFormat format=MediaFormat.createVideoFormat("video/avc",SIDE,SIDE);
            format.setInteger(MediaFormat.KEY_COLOR_FORMAT,MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420Flexible);
            format.setInteger(MediaFormat.KEY_BIT_RATE,4500000);
            format.setInteger(MediaFormat.KEY_FRAME_RATE,t.fps);
            format.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL,1);
            codec.configure(format,null,null,MediaCodec.CONFIGURE_FLAG_ENCODE);
            codec.start();
            mux=new MediaMuxer(fd,MediaMuxer.OutputFormat.MUXER_OUTPUT_MPEG_4);
            MediaCodec.BufferInfo info=new MediaCodec.BufferInfo();
            int sent=0,track=-1,last=-1,written=0;
            int[] pixels=new int[SIDE*SIDE];
            byte[] yuv=new byte[SIDE*SIDE*3/2];
            long progress=SystemClock.elapsedRealtime();
            while (true) {
                if (SystemClock.elapsedRealtime()-progress>30000) throw new IOException("Encoder stalled");
                int slot=sent<=t.frames ? codec.dequeueInputBuffer(5000) : -1;
                if (slot>=0) {
                    if (sent==t.frames) {
                        codec.queueInputBuffer(slot,0,0,t.micros(sent),MediaCodec.BUFFER_FLAG_END_OF_STREAM);
                    } else {
                        int sample=indices[t.sample(sent)];
                        if (sample!=last) {
                            Bitmap b=BitmapFactory.decodeFile(new File(folder,sample+".jpg").getPath());
                            if (b==null || b.getWidth()!=SIDE || b.getHeight()!=SIDE)
                                throw new IOException("Invalid recorded frame "+sample);
                            b.getPixels(pixels,0,SIDE,0,0,SIDE,SIDE);
                            b.recycle();
                            convert(pixels,yuv);
                            last=sample;
                        }
                        Image input=codec.getInputImage(slot);
                        if (input==null) throw new IOException("No flexible YUV input");
                        Image.Plane[] planes=input.getPlanes();
                        for (int k=0;k<3;k++) {
                            int w=k==0 ? SIDE : SIDE/2;
                            int base=k==0 ? 0 : SIDE*SIDE+(k-1)*w*w;
                            ByteBuffer buf=planes[k].getBuffer();
                            int stride=planes[k].getPixelStride(),start=buf.position();
                            for (int y=0;y<w;y++) {
                                int row=start+y*planes[k].getRowStride();
                                if (stride==1) { buf.position(row); buf.put(yuv,base+y*w,w); }
                                else for (int x=0;x<w;x++) buf.put(row+x*stride,yuv[base+y*w+x]);
                            }
                        }
                        codec.queueInputBuffer(slot,0,yuv.length,t.micros(sent),0);
                    }
                    ++sent;
                    progress=SystemClock.elapsedRealtime();
                }
                int out=codec.dequeueOutputBuffer(info,slot<0?5000:0);
                if (out==MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                    track=mux.addTrack(codec.getOutputFormat());
                    mux.start();
                } else if (out>=0) {
                    if (info.size>0 && (info.flags&MediaCodec.BUFFER_FLAG_CODEC_CONFIG)==0) {
                        mux.writeSampleData(track,codec.getOutputBuffer(out),info);
                        ++written;
                        synchronized(GalleryFilm.class) { result="running "+written+"/"+t.frames; }
                    }
                    codec.releaseOutputBuffer(out,false);
                    progress=SystemClock.elapsedRealtime();
                    if ((info.flags&MediaCodec.BUFFER_FLAG_END_OF_STREAM)!=0) break;
                }
            }
            if (written!=t.frames) throw new IOException("Incomplete movie");
            mux.stop();
        } finally {
            try { codec.release(); } finally { if (mux!=null) mux.release(); }
        }
    }

    private static void convert(int[] pixels,byte[] out) {
        int area=SIDE*SIDE;
        for (int i=0;i<area;i++) {
            int c=pixels[i], r=(c>>16)&255, g=(c>>8)&255, b=c&255;
            out[i]=(byte)(16+((66*r+129*g+25*b+128)>>8));
            if ((i&1)==0 && ((i/SIDE)&1)==0) {
                int j=area+(i/SIDE/2)*(SIDE/2)+(i%SIDE)/2;
                out[j]=(byte)(128+((-38*r-74*g+112*b+128)>>8));
                out[j+area/4]=(byte)(128+((112*r-94*g-18*b+128)>>8));
            }
        }
    }
}
