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

// -------------------------------------------------
// Power management
// -------------------------------------------------
// Pressing S1 now puts the ESP32 into DEEP SLEEP instead of just blanking
// the screen. While "off", the chip drops from ~40-80 mA to ~10 uA, and the
// whole board to a few mA (dominated by the onboard power LED + regulator,
// which cannot be switched off in software). Pressing S1 again wakes the
// chip (a full reset) and the GIF restarts from frame 0.
//
// Why this matters: even with the backlight off, an *awake* ESP32 keeps
// burning tens of mA - that is what was killing the battery overnight.

// 0 = wake only on button press.
// >0 = also wake every N minutes (useful if your power source cuts off when
//      the current draw is tiny, e.g. some USB power banks' auto-shutdown).
#define WAKE_EVERY_MINUTES 0

// Put the ST7789 controller itself to sleep before deep sleep (~1-2 mA).
// Safe: waking from deep sleep is a full reset and setup() re-inits the panel.
#define TFT_SLEEP_BEFORE_DEEP_SLEEP 1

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

      // S1 is active LOW: a press sleeps the chip (goToSleep does not
      // return, so a bounce cannot trigger it twice).
      if (buttonState == LOW) {
        goToSleep();
      }
    }
  }

  lastButtonReading = reading;
}


// -------------------------------------------------
// Deep sleep (does not return)
// -------------------------------------------------
void goToSleep() {
  Serial.println("S1 -> DEEP SLEEP");
  Serial.flush();

  // Backlight off right away, so the press gives instant feedback while
  // we wait for release below.
  digitalWrite(TFT_BL, LOW);

  // Wait for the button to be released BEFORE sleeping: the ext1 wake
  // condition is "GPIO35 LOW", and a held button is already LOW — the
  // chip would wake instantly and merely look like it reset. (Timeout:
  // a stuck button sleeps anyway -> one reset -> setup guard recovers.)
  unsigned long t0 = millis();
  while (digitalRead(S1_PIN) == LOW && millis() - t0 < 5000)
    delay(10);

  // The GIF loop holds an SPI transaction open (tft.startWrite) — end it
  // before talking to the controller, or the commands below can be dropped.
  tft.endWrite();

  // LCD controller OFF + sleep
  tft.writecommand(TFT_DISPOFF);
#if TFT_SLEEP_BEFORE_DEEP_SLEEP
  tft.writecommand(0x10);   // SLPIN: put the ST7789 into sleep mode
#endif

  Serial.end();             // UART off

#if WAKE_EVERY_MINUTES > 0
  esp_sleep_enable_timer_wakeup(
    (uint64_t)WAKE_EVERY_MINUTES * 60ULL * 1000000ULL);
#endif

  // S1 is on GPIO35, an RTC-capable input. The board has a pull-up on it
  // (that is why pinMode(INPUT) reads HIGH at rest), so a press pulls the
  // pin LOW and wakes the chip from deep sleep.
  esp_sleep_enable_ext1_wakeup(
    1ULL << S1_PIN, ESP_EXT1_WAKEUP_ALL_LOW);

  esp_deep_sleep_start();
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

  // -------------------------------------------------
  // If we woke with S1 still held, wait for release so
  // the wake-up press is not counted as a new press.
  // -------------------------------------------------
  unsigned long t0 = millis();
  while (digitalRead(S1_PIN) == LOW && millis() - t0 < 3000)
    delay(10);

  if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT1)
    Serial.println("Woke up: S1 button");
  else
    Serial.println("Woke up: timer or power-on");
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
