ffmpeg -i video.mp4 \                                                                                                                                                             ✔ ╱ 06:24:06 PM  
  -t 15 \
  -vf "fps=8,scale=240:135:flags=lanczos,split[s0][s1];[s0]palettegen=max_colors=64[p];[s1][p]paletteuse=dither=none" \
  -loop 0 output.gif