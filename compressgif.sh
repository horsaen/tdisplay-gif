# change fps and max colors to reduce gif size
ffmpeg -i input.gif \                                                                                                                                                           INT ✘ ╱ 06:24:34 PM  
-filter_complex "[0:v]fps=8,scale=240:135:flags=lanczos,split[a][b];[a]palettegen=max_colors=32:stats_mode=diff[p];[b][p]paletteuse=dither=none" \
output.gif