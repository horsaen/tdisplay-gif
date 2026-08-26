#define NORMAL_SPEED  // Comment out for frame rate render speed test

// Load GIF library
#include <AnimatedGIF.h>
AnimatedGIF gif;

// Example AnimatedGIF library image
#include "output.h"

// GIF image
#define GIF_IMAGE blinky

#include <SPI.h>
#include <TFT_eSPI.h>

TFT_eSPI tft = TFT_eSPI();

// -------------------------------------------------
// TTGO T-Display buttons
// -------------------------------------------------
#define S1_PIN 35

// -------------------------------------------------
// TTGO T-Display backlight
// -------------------------------------------------
#define TFT_BL 4

bool displayOn = true;

bool lastButtonReading = HIGH;
bool buttonState = HIGH;

unsigned long lastDebounceTime = 0;
const unsigned long debounceDelay = 50;

// -------------------------------------------------
// GIF rendering
// -------------------------------------------------
#define DISPLAY_WIDTH tft.width()
#define DISPLAY_HEIGHT tft.height()

#define BUFFER_SIZE 256

#ifdef USE_DMA
uint16_t usTemp[2][BUFFER_SIZE];
#else
uint16_t usTemp[1][BUFFER_SIZE];
#endif

bool dmaBuf = 0;


// -------------------------------------------------
// GIFDraw
// -------------------------------------------------
void GIFDraw(GIFDRAW *pDraw) {
  uint8_t *s;
  uint16_t *d, *usPalette;
  int x, y, iWidth, iCount;

  // Display bounds check and cropping
  iWidth = pDraw->iWidth;

  if (iWidth + pDraw->iX > DISPLAY_WIDTH)
    iWidth = DISPLAY_WIDTH - pDraw->iX;

  usPalette = pDraw->pPalette;

  y = pDraw->iY + pDraw->y;

  if (y >= DISPLAY_HEIGHT || pDraw->iX >= DISPLAY_WIDTH || iWidth < 1)
    return;

  // Old image disposal
  s = pDraw->pPixels;

  if (pDraw->ucDisposalMethod == 2) {
    for (x = 0; x < iWidth; x++) {
      if (s[x] == pDraw->ucTransparent)
        s[x] = pDraw->ucBackground;
    }

    pDraw->ucHasTransparency = 0;
  }

  // Apply new pixels
  if (pDraw->ucHasTransparency) {
    uint8_t *pEnd;
    uint8_t c;
    uint8_t ucTransparent = pDraw->ucTransparent;

    pEnd = s + iWidth;
    x = 0;
    iCount = 0;

    while (x < iWidth) {
      c = ucTransparent - 1;
      d = &usTemp[0][0];

      while (
        c != ucTransparent &&
        s < pEnd &&
        iCount < BUFFER_SIZE
      ) {
        c = *s++;

        if (c == ucTransparent) {
          s--;
        } else {
          *d++ = usPalette[c];
          iCount++;
        }
      }

      if (iCount) {
        tft.setAddrWindow(
          pDraw->iX + x,
          y,
          iCount,
          1
        );

        tft.pushPixels(usTemp, iCount);

        x += iCount;
        iCount = 0;
      }

      // Look for transparent pixels
      c = ucTransparent;

      while (c == ucTransparent && s < pEnd) {
        c = *s++;

        if (c == ucTransparent)
          x++;
        else
          s--;
      }
    }

  } else {
    s = pDraw->pPixels;

    // First pass
    if (iWidth <= BUFFER_SIZE) {
      for (iCount = 0; iCount < iWidth; iCount++)
        usTemp[dmaBuf][iCount] = usPalette[*s++];
    } else {
      for (iCount = 0; iCount < BUFFER_SIZE; iCount++)
        usTemp[dmaBuf][iCount] = usPalette[*s++];
    }

#ifdef USE_DMA

    tft.dmaWait();

    tft.setAddrWindow(
      pDraw->iX,
      y,
      iWidth,
      1
    );

    tft.pushPixelsDMA(
      &usTemp[dmaBuf][0],
      iCount
    );

    dmaBuf = !dmaBuf;

#else

    tft.setAddrWindow(
      pDraw->iX,
      y,
      iWidth,
      1
    );

    tft.pushPixels(
      &usTemp[0][0],
      iCount
    );

#endif

    iWidth -= iCount;

    // Loop if pixel buffer is smaller than width
    while (iWidth > 0) {

      if (iWidth <= BUFFER_SIZE) {
        for (iCount = 0; iCount < iWidth; iCount++)
          usTemp[dmaBuf][iCount] = usPalette[*s++];
      } else {
        for (iCount = 0; iCount < BUFFER_SIZE; iCount++)
          usTemp[dmaBuf][iCount] = usPalette[*s++];
      }

#ifdef USE_DMA

      tft.dmaWait();

      tft.pushPixelsDMA(
        &usTemp[dmaBuf][0],
        iCount
      );

      dmaBuf = !dmaBuf;

#else

      tft.pushPixels(
        &usTemp[0][0],
        iCount
      );

#endif

      iWidth -= iCount;
    }
  }
}


// -------------------------------------------------
// Button handling
// -------------------------------------------------
void handleButton() {
  bool reading = digitalRead(S1_PIN);

  // Button reading changed
  if (reading != lastButtonReading) {
    lastDebounceTime = millis();
  }

  // Reading has been stable long enough
  if ((millis() - lastDebounceTime) > debounceDelay) {

    if (reading != buttonState) {
      buttonState = reading;

      // S1 is active LOW
      if (buttonState == LOW) {

        displayOn = !displayOn;

        if (displayOn) {
          // Turn backlight on
          digitalWrite(TFT_BL, HIGH);

          Serial.println("Display ON");

        } else {
          // Turn backlight off
          digitalWrite(TFT_BL, LOW);

          Serial.println("Display OFF");
        }
      }
    }
  }

  lastButtonReading = reading;
}


// -------------------------------------------------
// Setup
// -------------------------------------------------
void setup() {
  Serial.begin(115200);

  // -------------------------------------------------
  // S1 button
  // -------------------------------------------------
  pinMode(S1_PIN, INPUT);

  // -------------------------------------------------
  // Backlight
  // -------------------------------------------------
  pinMode(TFT_BL, OUTPUT);
  digitalWrite(TFT_BL, HIGH);

  // -------------------------------------------------
  // TFT
  // -------------------------------------------------
  tft.begin();

#ifdef USE_DMA
  tft.initDMA();
#endif

  tft.setRotation(1);
  tft.fillScreen(TFT_BLACK);

  // -------------------------------------------------
  // GIF
  // -------------------------------------------------
  gif.begin(BIG_ENDIAN_PIXELS);
}


// -------------------------------------------------
// Main loop
// -------------------------------------------------
#ifdef NORMAL_SPEED

void loop() {

  // Check button before starting GIF
  handleButton();

  if (gif.open(
        (uint8_t *)output,
        sizeof(output),
        GIFDraw
      )) {

    Serial.printf(
      "Successfully opened GIF; Canvas size = %d x %d\n",
      gif.getCanvasWidth(),
      gif.getCanvasHeight()
    );

    tft.startWrite();

    // Play GIF
    while (gif.playFrame(true, NULL)) {

      // Check S1 every frame
      handleButton();

      yield();
    }

    gif.close();

    tft.endWrite();
  }
}

#else

// -------------------------------------------------
// Maximum rendering speed test
// -------------------------------------------------
void loop() {

  long lTime = micros();
  int iFrames = 0;

  if (gif.open(
        (uint8_t *)output,
        sizeof(output),
        GIFDraw
      )) {

    tft.startWrite();

    while (gif.playFrame(false, NULL)) {

      iFrames++;

      // Check button
      handleButton();

      yield();
    }

    gif.close();

    tft.endWrite();

    lTime = micros() - lTime;

    Serial.print(
      iFrames / (lTime / 1000000.0)
    );

    Serial.println(" fps");
  }
}

#endif
