#include "die_reader.h"
#include <esp_heap_caps.h>
#include <math.h>
#include <string.h>

namespace DieReaderConfig
{
  // Wide enough to cover the landing area for two dice side by side: tune
  // with the 'f' serial command (full-frame view with the ROI outlined).
  uint16_t roiX = 10, roiY = 10, roiW = 300, roiH = 220;
  bool pipsAreDark = true;
  // Shape filtering, matching the technique in
  // https://github.com/0015/ESP32-OpenCV-Projects/blob/main/dice_dice/README.md:
  // pips are round, so reject blobs that are stretched-out or don't fill
  // their own bounding box well (shadows, gradient edges, motion blur).
  float minAspectRatio = 0.55f; // min(bboxW,bboxH) / max(bboxW,bboxH)
  float minExtent = 0.55f;      // area / (bboxW * bboxH)
  // On real frames, pips on the side of a die measured 0.34-0.52 and pips on
  // the top face 0.72-1.00.
  float minRoundness = 0.62f;

  uint8_t dieSize = 41; // first-boot value - see loadTuningConfig() in main.cpp
}

using namespace DieReaderConfig;

// Adaptive (local-mean) thresholding: a pixel counts as a pip when it's more
// than ADAPTIVE_OFFSET darker (or lighter, if !pipsAreDark) than the average
// brightness around it, rather than compared against one cutoff for the whole
// ROI, which varying background and lighting would pull around. On real
// frames, 18-22 found every pip in both overexposed and dim light.
static const uint8_t ADAPTIVE_OFFSET = 20;

// Radius of that neighborhood: well below a die face, so it doesn't reach the
// background around the die.
static uint8_t adaptiveRadius()
{
  return max(2, (int)lroundf(dieSize * 0.15f));
}

// Accepted pip area, in pixels. Pips measured 1.7-4.7% of the die face; the
// range is wide because the shape checks do the real filtering.
static uint32_t minPipArea()
{
  return (uint32_t)(dieSize * dieSize * 0.012f);
}
static uint32_t maxPipArea()
{
  return (uint32_t)(dieSize * dieSize * 0.3f);
}

// Separable box blur (horizontal pass then vertical pass), each done with
// an O(1)-per-pixel sliding window sum - unlike a naive O(radius^2)-per-
// pixel box blur, this stays cheap even at the larger radius used for the
// adaptive-threshold local-mean estimate below. Edge pixels use a smaller
// window (whatever's in bounds) rather than padding, same as a naive blur
// would via clamped sampling.
static void boxBlur(const uint8_t *src, uint8_t *dst, uint16_t w, uint16_t h, uint8_t radius, uint8_t *scratch)
{
  // Horizontal pass: src -> scratch.
  for (uint16_t row = 0; row < h; row++)
  {
    const uint8_t *srcRow = src + (size_t)row * w;
    uint8_t *dstRow = scratch + (size_t)row * w;
    uint32_t sum = 0;
    uint16_t count = 0;
    for (int c = 0; c <= radius && c < w; c++)
    {
      sum += srcRow[c];
      count++;
    }
    dstRow[0] = (uint8_t)(sum / count);
    for (uint16_t col = 1; col < w; col++)
    {
      int addCol = col + radius;
      if (addCol < w)
      {
        sum += srcRow[addCol];
        count++;
      }
      int removeCol = col - radius - 1;
      if (removeCol >= 0)
      {
        sum -= srcRow[removeCol];
        count--;
      }
      dstRow[col] = (uint8_t)(sum / count);
    }
  }

  // Vertical pass: scratch -> dst.
  for (uint16_t col = 0; col < w; col++)
  {
    uint32_t sum = 0;
    uint16_t count = 0;
    for (int r = 0; r <= radius && r < h; r++)
    {
      sum += scratch[(size_t)r * w + col];
      count++;
    }
    dst[col] = (uint8_t)(sum / count);
    for (uint16_t row = 1; row < h; row++)
    {
      int addRow = row + radius;
      if (addRow < h)
      {
        sum += scratch[(size_t)addRow * w + col];
        count++;
      }
      int removeRow = row - radius - 1;
      if (removeRow >= 0)
      {
        sum -= scratch[(size_t)removeRow * w + col];
        count--;
      }
      dst[(size_t)row * w + col] = (uint8_t)(sum / count);
    }
  }
}

// 3x3 binary dilate: a pixel becomes foreground if any of its 8 neighbors
// (or itself) is. Out-of-bounds neighbors count as background.
static void dilate3x3(const uint8_t *src, uint8_t *dst, uint16_t w, uint16_t h)
{
  for (uint16_t row = 0; row < h; row++)
  {
    for (uint16_t col = 0; col < w; col++)
    {
      uint8_t v = 0;
      for (int dy = -1; dy <= 1 && !v; dy++)
      {
        int sy = row + dy;
        if (sy < 0 || sy >= h)
          continue;
        for (int dx = -1; dx <= 1; dx++)
        {
          int sx = col + dx;
          if (sx < 0 || sx >= w)
            continue;
          if (src[(size_t)sy * w + sx])
          {
            v = 1;
            break;
          }
        }
      }
      dst[(size_t)row * w + col] = v;
    }
  }
}

// 3x3 binary erode: a pixel stays foreground only if all 8 neighbors (and
// itself) are too. Out-of-bounds neighbors count as background, so blobs
// touching the ROI edge shrink further - fine, they get rejected later
// anyway (see touchesBorder below).
static void erode3x3(const uint8_t *src, uint8_t *dst, uint16_t w, uint16_t h)
{
  for (uint16_t row = 0; row < h; row++)
  {
    for (uint16_t col = 0; col < w; col++)
    {
      uint8_t v = 1;
      for (int dy = -1; dy <= 1 && v; dy++)
      {
        int sy = row + dy;
        if (sy < 0 || sy >= h)
        {
          v = 0;
          break;
        }
        for (int dx = -1; dx <= 1; dx++)
        {
          int sx = col + dx;
          if (sx < 0 || sx >= w || !src[(size_t)sy * w + sx])
          {
            v = 0;
            break;
          }
        }
      }
      dst[(size_t)row * w + col] = v;
    }
  }
}

void computeForegroundMask(const uint8_t *roiPixels, uint16_t rw, uint16_t rh, uint8_t *mask)
{
  uint32_t pixelCount = (uint32_t)rw * rh;
  uint8_t *scratch = (uint8_t *)heap_caps_malloc(pixelCount, MALLOC_CAP_SPIRAM);
  uint8_t *smallBlurred = (uint8_t *)heap_caps_malloc(pixelCount, MALLOC_CAP_SPIRAM);
  uint8_t *localMean = (uint8_t *)heap_caps_malloc(pixelCount, MALLOC_CAP_SPIRAM);
  if (!scratch || !smallBlurred || !localMean)
  {
    heap_caps_free(scratch);
    heap_caps_free(smallBlurred);
    heap_caps_free(localMean);
    memset(mask, 0, pixelCount);
    return;
  }

  // Small blur (stand-in for cv::GaussianBlur): smooths sensor noise/
  // speckle so it doesn't fragment real pips or create spurious tiny
  // blobs - see https://github.com/0015/ESP32-OpenCV-Projects/blob/main/dice_dice/README.md.
  boxBlur(roiPixels, smallBlurred, rw, rh, 1, scratch);
  // Large-radius blur of the ORIGINAL (unsmoothed) pixels: an estimate of
  // "what's the die face's own brightness right around here", which a
  // pip's own darkness barely dents given a window several times its size.
  boxBlur(roiPixels, localMean, rw, rh, adaptiveRadius(), scratch);

  for (uint32_t i = 0; i < pixelCount; i++)
  {
    int diff = pipsAreDark ? ((int)localMean[i] - smallBlurred[i]) : ((int)smallBlurred[i] - localMean[i]);
    mask[i] = diff > ADAPTIVE_OFFSET ? 1 : 0;
  }

  // Morphological closing (dilate then erode): a glossy pip can catch a
  // small specular highlight that splits it into two smaller blobs in the
  // raw mask above - closing bridges a gap like that back together
  // without changing a blob's rough size/position, so one real pip stays
  // one blob instead of getting double-counted.
  dilate3x3(mask, scratch, rw, rh);
  erode3x3(scratch, mask, rw, rh);

  heap_caps_free(scratch);
  heap_caps_free(smallBlurred);
  heap_caps_free(localMean);
}

// Splits the accepted pip blobs into two spatial clusters (one per die)
// with a small fixed-iteration k-means (k=2). Dice pip patterns are
// compact and, once rolled, normally land with clear space between the
// two dice, so this converges reliably in a handful of iterations without
// needing anything fancier. Seeds from the two mutually farthest-apart
// blobs so the initial split is already close to correct.
static void splitIntoTwoDice(const DieBlob *blobs, uint8_t count, uint8_t (&assignment)[MAX_PIP_BLOBS])
{
  if (count == 0)
    return;

  uint8_t seedA = 0, seedB = 0;
  uint32_t bestDist = 0;
  for (uint8_t i = 0; i < count; i++)
  {
    for (uint8_t j = i + 1; j < count; j++)
    {
      int32_t dx = (int32_t)blobs[i].x - blobs[j].x;
      int32_t dy = (int32_t)blobs[i].y - blobs[j].y;
      uint32_t d = (uint32_t)(dx * dx + dy * dy);
      if (d > bestDist)
      {
        bestDist = d;
        seedA = i;
        seedB = j;
      }
    }
  }

  float cxA = blobs[seedA].x, cyA = blobs[seedA].y;
  float cxB = blobs[seedB].x, cyB = blobs[seedB].y;

  for (int iter = 0; iter < 6; iter++)
  {
    for (uint8_t i = 0; i < count; i++)
    {
      float dxA = blobs[i].x - cxA, dyA = blobs[i].y - cyA;
      float dxB = blobs[i].x - cxB, dyB = blobs[i].y - cyB;
      assignment[i] = (dxA * dxA + dyA * dyA <= dxB * dxB + dyB * dyB) ? 0 : 1;
    }

    float sumXA = 0, sumYA = 0, sumXB = 0, sumYB = 0;
    uint8_t nA = 0, nB = 0;
    for (uint8_t i = 0; i < count; i++)
    {
      if (assignment[i] == 0)
      {
        sumXA += blobs[i].x;
        sumYA += blobs[i].y;
        nA++;
      }
      else
      {
        sumXB += blobs[i].x;
        sumYB += blobs[i].y;
        nB++;
      }
    }
    if (nA > 0)
    {
      cxA = sumXA / nA;
      cyA = sumYA / nA;
    }
    if (nB > 0)
    {
      cxB = sumXB / nB;
      cyB = sumYB / nB;
    }
  }

  // Report die1 as the leftmost cluster, die2 as the rightmost, so the
  // web UI/serial output is stable rather than swapping labels frame to
  // frame.
  if (cxA > cxB)
  {
    for (uint8_t i = 0; i < count; i++)
      assignment[i] = 1 - assignment[i];
  }
}

static float pipDistance(const DieBlob &a, const DieBlob &b)
{
  float dx = (float)a.x - b.x, dy = (float)a.y - b.y;
  return sqrtf(dx * dx + dy * dy);
}

static float maxPipDistance(const DieBlob *pips, uint8_t count)
{
  float longest = 0;
  for (uint8_t i = 0; i < count; i++)
    for (uint8_t j = i + 1; j < count; j++)
      longest = max(longest, pipDistance(pips[i], pips[j]));
  return longest;
}

// Whether all pips fit on a single die face. The farthest-apart pips on one
// face (opposite corners) are about 0.78 die widths apart, while two dice
// always have a pair at least a full die width apart, even when touching.
static bool fitOnOneFace(const DieBlob *pips, uint8_t count)
{
  return maxPipDistance(pips, count) <= dieSize * 0.88f;
}

// Whether these blobs could be one die's complete face: 1-6 pips that fit on
// one face, are point-symmetric around their center, and - for 2 and up -
// include two opposite corners, as every real face does. Catches most cases
// of a missed pip or a stray blob.
static bool isPlausibleFace(const DieBlob *pips, uint8_t count)
{
  if (count < 1 || count > 6 || !fitOnOneFace(pips, count))
    return false;
  if (count >= 2 && maxPipDistance(pips, count) < dieSize * 0.66f)
    return false;

  float cx = 0, cy = 0;
  for (uint8_t i = 0; i < count; i++)
  {
    cx += (float)pips[i].x / count;
    cy += (float)pips[i].y / count;
  }
  const float tolerance = dieSize * 0.12f;
  for (uint8_t i = 0; i < count; i++)
  {
    bool mirrored = false;
    for (uint8_t j = 0; j < count && !mirrored; j++)
    {
      float dx = 2 * cx - pips[i].x - pips[j].x, dy = 2 * cy - pips[i].y - pips[j].y;
      mirrored = dx * dx + dy * dy <= tolerance * tolerance;
    }
    if (!mirrored)
      return false;
  }
  return true;
}

static DieBlob centerOf(const DieBlob *pips, uint8_t count)
{
  uint32_t x = 0, y = 0;
  for (uint8_t i = 0; i < count; i++)
  {
    x += pips[i].x;
    y += pips[i].y;
  }
  return {(uint16_t)(x / count), (uint16_t)(y / count), 0};
}

// Counts the pips on a die's top face. Away from the middle of the frame the
// camera also sees pips on the side of a die, so if the blobs don't form a
// face as they are, this looks for the fewest (up to 3) that can be left out
// to get one. Only blobs beyond the edge of that face may be left out - an
// incomplete face must stay invalid, not turn into a smaller number.
static DieReading readFace(const DieBlob *pips, uint8_t count)
{
  if (isPlausibleFace(pips, count))
    return {true, count};
  if (count > 9)
    return {false, count};

  for (uint8_t drop = 1; drop <= 3 && drop < count; drop++)
  {
    for (uint16_t dropMask = 1; dropMask < (1u << count); dropMask++)
    {
      if (__builtin_popcount(dropMask) != drop)
        continue;
      DieBlob face[9];
      uint8_t faceCount = 0;
      for (uint8_t i = 0; i < count; i++)
        if (!(dropMask & (1u << i)))
          face[faceCount++] = pips[i];
      if (!isPlausibleFace(face, faceCount))
        continue;

      DieBlob center = centerOf(face, faceCount);
      bool allOutside = true;
      for (uint8_t i = 0; i < count; i++)
        if ((dropMask & (1u << i)) && pipDistance(pips[i], center) < dieSize * 0.55f)
          allOutside = false;
      if (allOutside)
        return {true, faceCount};
    }
  }
  return {false, count};
}

// Two-pass connected-component labeling (4-connectivity) with union-find,
// over just the ROI, followed by a 2-way spatial split so each die's pips
// are counted separately. Runs entirely on PSRAM-backed scratch buffers so
// it doesn't compete with the camera driver's internal-RAM budget.
TwoDiceReading readTwoDiceFromGrayscale(const uint8_t *pixels, uint16_t width, uint16_t height, uint16_t stride)
{
  TwoDiceReading result = {};
  result.valid = false;

  uint16_t rx = roiX, ry = roiY, rw = roiW, rh = roiH;
  if (rx + rw > width)
    rw = width - rx;
  if (ry + rh > height)
    rh = height - ry;

  uint32_t pixelCount = (uint32_t)rw * rh;

  // Copy the ROI into a contiguous PSRAM buffer and build the adaptive
  // foreground mask (see computeForegroundMask() above) - local-mean
  // thresholding instead of one global cutoff, since the ROI is wide
  // enough to cover two dice and the background between/around them.
  uint8_t *roiCopy = (uint8_t *)heap_caps_malloc(pixelCount, MALLOC_CAP_SPIRAM);
  uint8_t *mask = (uint8_t *)heap_caps_malloc(pixelCount, MALLOC_CAP_SPIRAM);
  if (!roiCopy || !mask)
  {
    heap_caps_free(roiCopy);
    heap_caps_free(mask);
    return result;
  }
  for (uint16_t row = 0; row < rh; row++)
    memcpy(roiCopy + (size_t)row * rw, pixels + (size_t)(ry + row) * stride + rx, rw);
  computeForegroundMask(roiCopy, rw, rh, mask);
  heap_caps_free(roiCopy);

  result.threshold = ADAPTIVE_OFFSET; // not a pixel cutoff anymore, just the offset used - kept for API/debug continuity

  uint16_t *labels = (uint16_t *)heap_caps_malloc(pixelCount * sizeof(uint16_t), MALLOC_CAP_SPIRAM);
  if (!labels)
  {
    // PSRAM not available/fragmented - bail out cleanly rather than crash.
    heap_caps_free(mask);
    return result;
  }
  memset(labels, 0, pixelCount * sizeof(uint16_t));

  // Union-find over provisional labels. Sized generously; two dice have at
  // most 12 pips so this will never come close to filling up in practice,
  // but a bad threshold on a noisy frame could produce many tiny spurious
  // blobs, so keep a real cap.
  const uint16_t MAX_LABELS = 4096;
  uint16_t *parent = (uint16_t *)heap_caps_malloc(MAX_LABELS * sizeof(uint16_t), MALLOC_CAP_SPIRAM);
  if (!parent)
  {
    heap_caps_free(labels);
    heap_caps_free(mask);
    return result;
  }
  uint16_t nextLabel = 1;

  auto isForeground = [&](uint16_t col, uint16_t row) -> bool
  {
    return mask[(size_t)row * rw + col] != 0;
  };

  auto find = [&](uint16_t l) -> uint16_t
  {
    while (parent[l] != l)
      l = parent[l];
    return l;
  };
  auto unite = [&](uint16_t a, uint16_t b)
  {
    a = find(a);
    b = find(b);
    if (a != b)
      parent[max(a, b)] = min(a, b);
  };

  // Pass 1: assign provisional labels, recording equivalences.
  for (uint16_t row = 0; row < rh; row++)
  {
    for (uint16_t col = 0; col < rw; col++)
    {
      if (!isForeground(col, row))
        continue;

      uint16_t leftLabel = (col > 0) ? labels[(size_t)row * rw + (col - 1)] : 0;
      uint16_t upLabel = (row > 0) ? labels[(size_t)(row - 1) * rw + col] : 0;

      uint16_t assigned;
      if (leftLabel == 0 && upLabel == 0)
      {
        if (nextLabel >= MAX_LABELS)
          continue; // give up on further new blobs rather than overflow
        assigned = nextLabel;
        parent[nextLabel] = nextLabel;
        nextLabel++;
      }
      else if (leftLabel != 0 && upLabel == 0)
      {
        assigned = leftLabel;
      }
      else if (leftLabel == 0 && upLabel != 0)
      {
        assigned = upLabel;
      }
      else
      {
        assigned = min(leftLabel, upLabel);
        unite(leftLabel, upLabel);
      }
      labels[(size_t)row * rw + col] = assigned;
    }
  }

  // Pass 2: resolve each pixel's label to its root, accumulate per-blob
  // area/centroid/bounding box, and flag blobs that touch the ROI edge
  // (almost always a shadow or lighting gradient clipped by the crop, not
  // a real pip).
  struct BlobAccum
  {
    uint32_t area = 0;
    uint32_t sumX = 0, sumY = 0;
    uint64_t sumXX = 0, sumYY = 0, sumXY = 0;
    uint16_t minX = UINT16_MAX, maxX = 0, minY = UINT16_MAX, maxY = 0;
    bool touchesBorder = false;
  };
  BlobAccum *accum = new BlobAccum[nextLabel];

  for (uint16_t row = 0; row < rh; row++)
  {
    for (uint16_t col = 0; col < rw; col++)
    {
      uint16_t l = labels[(size_t)row * rw + col];
      if (l == 0)
        continue;
      uint16_t root = find(l);
      BlobAccum &b = accum[root];
      b.area++;
      b.sumX += col;
      b.sumY += row;
      b.sumXX += (uint32_t)col * col;
      b.sumYY += (uint32_t)row * row;
      b.sumXY += (uint32_t)col * row;
      if (col < b.minX) b.minX = col;
      if (col > b.maxX) b.maxX = col;
      if (row < b.minY) b.minY = row;
      if (row > b.maxY) b.maxY = row;
      if (col == 0 || row == 0 || col == rw - 1 || row == rh - 1)
        b.touchesBorder = true;
    }
  }

  // Pips are round, so a real pip's blob should roughly fill a square
  // bounding box (aspect ratio near 1) and fill most of that box (high
  // extent). Shadows, gradient edges and thin noise streaks tend to be
  // long and thin, or fill only a sliver of their bounding box - reject
  // those instead of just going on area.
  DieBlob accepted[MAX_PIP_BLOBS];
  uint8_t acceptedCount = 0;
  for (uint16_t l = 1; l < nextLabel && acceptedCount < MAX_PIP_BLOBS; l++)
  {
    if (find(l) != l)
      continue; // not a root, already merged into another blob
    BlobAccum &b = accum[l];
    if (b.area == 0 || b.touchesBorder)
      continue;
    if (b.area < minPipArea() || b.area > maxPipArea())
      continue;

    uint16_t bboxW = b.maxX - b.minX + 1;
    uint16_t bboxH = b.maxY - b.minY + 1;
    float aspectRatio = (float)min(bboxW, bboxH) / (float)max(bboxW, bboxH);
    float extent = (float)b.area / (float)((uint32_t)bboxW * bboxH);
    if (aspectRatio < minAspectRatio || extent < minExtent)
      continue;

    // Axes of the best-fit ellipse, from the blob's second moments.
    double meanX = (double)b.sumX / b.area, meanY = (double)b.sumY / b.area;
    float varX = (double)b.sumXX / b.area - meanX * meanX;
    float varY = (double)b.sumYY / b.area - meanY * meanY;
    float covXY = (double)b.sumXY / b.area - meanX * meanY;
    float mid = (varX + varY) / 2;
    float spread = sqrtf((varX - varY) * (varX - varY) / 4 + covXY * covXY);
    if (mid - spread < minRoundness * minRoundness * (mid + spread))
      continue;

    accepted[acceptedCount].x = (uint16_t)(b.sumX / b.area);
    accepted[acceptedCount].y = (uint16_t)(b.sumY / b.area);
    accepted[acceptedCount].area = (uint16_t)b.area;
    acceptedCount++;
  }

  delete[] accum;
  heap_caps_free(parent);
  heap_caps_free(labels);
  heap_caps_free(mask);

  result.blobsFound = acceptedCount;
  memcpy(result.blobs, accepted, sizeof(DieBlob) * acceptedCount);

  uint8_t assignment[MAX_PIP_BLOBS] = {0};
  // Only one die in view: leave everything on die1 rather than splitting its
  // pips into two dice that aren't there.
  if (!fitOnOneFace(accepted, acceptedCount))
    splitIntoTwoDice(accepted, acceptedCount, assignment);

  DieBlob pips1[MAX_PIP_BLOBS], pips2[MAX_PIP_BLOBS];
  uint8_t count1 = 0, count2 = 0;
  for (uint8_t i = 0; i < acceptedCount; i++)
  {
    if (assignment[i] == 0)
      pips1[count1++] = accepted[i];
    else
      pips2[count2++] = accepted[i];
  }

  // Two dice can't be closer together than one die width - this is a single
  // die with pips visible on its side.
  if (count1 > 0 && count2 > 0 &&
      pipDistance(centerOf(pips1, count1), centerOf(pips2, count2)) < dieSize * 0.9f)
  {
    memcpy(pips1, accepted, sizeof(DieBlob) * acceptedCount);
    count1 = acceptedCount;
    count2 = 0;
  }

  result.die1 = readFace(pips1, count1);
  result.die2 = readFace(pips2, count2);
  result.valid = result.die1.valid && result.die2.valid;

  return result;
}
