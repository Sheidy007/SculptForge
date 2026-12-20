package org.sculptforge.app;

public final class FilmTimingTest {
    static void check(boolean pass) { if (!pass) throw new AssertionError(); }
    public static void main(String[] argv) {
        for (int count:new int[]{1,2,90,450,451,5000,1000000}) {
            FilmTiming t=new FilmTiming(count,15,8);
            check(t.frames==450 && t.micros(t.frames)==15000000);
            check(t.sample(0)==0 && t.sample(449)==count-1);
            for (int i=1;i<t.frames;i++) {
                int delta=t.sample(i)-t.sample(i-1);
                check(delta>=0 && (count>450 || delta<=1));
            }
            FilmTiming full=new FilmTiming(count,0,6);
            check(full.frames==count && full.fps==6 && full.sample(count-1)==count-1);
        }
        System.out.println("FilmTimingTest passed");
    }
}
