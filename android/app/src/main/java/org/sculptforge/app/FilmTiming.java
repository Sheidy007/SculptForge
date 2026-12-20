// SPDX-License-Identifier: GPL-3.0-or-later
package org.sculptforge.app;

final class FilmTiming {
    final int source, frames, fps;
    FilmTiming(int count, int seconds, int speed) {
        if (count<1 || count>1000000 || seconds<0 || seconds>600 || speed<1 || speed>30)
            throw new IllegalArgumentException("Invalid duration or frame count");
        source=count;
        fps=seconds==0 ? speed : 30;
        frames=seconds==0 ? count : seconds*fps;
    }
    int sample(int frame) {
        return frames==1 ? 0 : (int)Math.round((double)frame*(source-1)/(frames-1));
    }
    long micros(int frame) { return frame*1000000L/fps; }
}
