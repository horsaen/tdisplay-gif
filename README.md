Thanks to [image_to_c](https://github.com/bitbank2/image_to_c) for making this easy.

# TDisplay GIF

Suite of tools in order to display gifs on random Chinese TDisplay ESP32s.

## Workflow

### Display GIF

1. Get GIF
2. Compress GIF (if needed) using compressgif.sh. Some files may need more or less compression, play w/ the variables to obtain sizing that will fit on the ESP32
3. Convert GIF to a header file. Thanks to image_to_c
4. Using the INO file, build and upload to your ESP32

(also sets the right button as an on/off switch for the display)

#### Other formats

Other formats will need to be converted to a gif, scripts are provided, videos only contain first 15s of a clip, please edit accordingly.

Do note, the executable on this repo was build for my x86_64 cpu. If you have otherwise, visit the linked repo and build from source.