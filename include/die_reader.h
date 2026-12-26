#pragma once
#include <Arduino.h>

// Reads the pip counts off two physical dice from a single camera frame.
// Pure image processing - doesn't touch the camera itself, so it's easy to
// unit-test against a captured frame independently of the sensor.

// Up to 2 dice x 6 pips, plus slack for stray noise blobs and pips visible on
// the side of a die near the edge of the frame.
#define MAX_PIP_BLOBS 20

struct DieBlob
{
  uint16_t x, y;  // centroid, in ROI-local pixel coordinates
  uint16_t area;  // pixel count
};

// One die's worth of pips, after splitting the ROI's blobs by die.
struct DieReading
{
  bool valid;       // false if this die's blobs don't form a complete 1-6 face
  uint8_t pipCount; // 1-6 when valid
};

struct TwoDiceReading
{
  bool valid;               // true only when BOTH dice read a valid 1-6 pip count
  DieReading die1, die2;    // die1 = leftmost cluster, die2 = rightmost
  uint8_t blobsFound;       // total accepted pip blobs across both dice, for debugging
  DieBlob blobs[MAX_PIP_BLOBS];
  uint8_t threshold;        // the Otsu threshold actually used, for debugging
  uint8_t samples = 1;         // how many captures were combined into this reading
  uint8_t agreeingSamples = 1; // how many of those samples agreed on both pip counts
};

// Tunable parameters (extern so main.cpp can tweak them at runtime while
// calibrating against the real camera/lighting setup).
namespace DieReaderConfig
{
  // Region of interest within the full camera frame, in pixels. Needs to
  // cover the whole area both dice can land in - wider than a single-die
  // ROI. Defaults assume a 320x240 (QVGA) grayscale frame.
  extern uint16_t roiX, roiY, roiW, roiH;

  // true: pips are darker than the die face (e.g. white die, black pips -
  // the common case). false: pips are lighter than the face.
  extern bool pipsAreDark;

  // Accepted blob area range, in pixels, after downscaling to the ROI.
  // Tune these to the pip size at your camera's distance/resolution.
  extern uint16_t minBlobArea;
  extern uint16_t maxBlobArea;

  // Shape filtering: pips are round, so reject blobs that are stretched-out
  // or don't fill their own bounding box well (shadows, gradient edges,
  // motion blur). See https://github.com/0015/ESP32-OpenCV-Projects/blob/main/dice_dice/README.md.
  extern float minAspectRatio; // min(bboxW,bboxH) / max(bboxW,bboxH)
  extern float minExtent;      // area / (bboxW * bboxH)

  // Minor/major axis of the blob's best-fit ellipse, at any angle (the
  // bounding box above misses a diagonal streak). Rejects pips seen on the
  // side of a die, which the camera's viewing angle flattens.
  extern float minRoundness;

  // Adaptive (local-mean) thresholding: a pixel counts as a pip when it's
  // more than `adaptiveOffset` darker (or lighter, if !pipsAreDark) than
  // the average brightness of its own neighborhood, rather than compared
  // against one single threshold for the whole ROI. This matters once the
  // ROI is wide enough to cover two dice - a single global cutoff (e.g.
  // Otsu) gets pulled around by whatever fraction of the ROI is
  // background/table versus die face, which varies a lot more across a
  // two-die ROI than a tight single-die crop ever did, and can misjudge
  // pips that are visually obvious to a human. `adaptiveRadius` sets the
  // neighborhood size (pixels); should be a few times the pip radius so
  // the local average isn't itself dominated by the pip it's testing.
  extern uint8_t adaptiveRadius;
  extern uint8_t adaptiveOffset;

  // Width of one die face in the camera image, in pixels. Used to tell one
  // die from two: pips on one face are always closer together than the
  // centers of two dice can be.
  extern uint8_t dieSize;
}

// Builds the foreground/background pip mask for an already ROI-cropped
// grayscale buffer (rw*rh bytes, contiguous), using the adaptive
// thresholding described above. mask must have rw*rh bytes; each entry is
// 1 (pip) or 0 (background). Exposed separately from
// readTwoDiceFromGrayscale() so the 'c' serial debug command can render
// exactly what the detection pipeline sees.
void computeForegroundMask(const uint8_t *roiPixels, uint16_t rw, uint16_t rh, uint8_t *mask);

// Runs the full pipeline (adaptive threshold -> connected components ->
// shape filter -> 2-cluster split) on a grayscale image (one byte per
// pixel, row-major, `stride` bytes per row - normally equal to the image
// width) and reports a pip count per die.
TwoDiceReading readTwoDiceFromGrayscale(const uint8_t *pixels, uint16_t width, uint16_t height, uint16_t stride);
