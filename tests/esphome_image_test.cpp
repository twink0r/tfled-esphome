// Native test harness for the ESPHome program-image builder.
//
// It builds the same program image as the C++ component does and writes it to a file, so that
// tests/test_esphome_component.py can compare it byte by byte with the Python reference.
//
// Usage: tfled_image_test <out-file> <width> <height> <scale> <effect> <align> <speed> <seed> <text>

#include "tfled_image.h"

#include <cstdio>
#include <cstdlib>
#include <string>

using namespace esphome::tfled;

int main(int argc, char **argv) {
  if (argc < 10) {
    fprintf(stderr, "usage: %s out w h scale effect align speed seed text\n", argv[0]);
    return 2;
  }
  const uint16_t w = (uint16_t) atoi(argv[2]);
  const uint16_t h = (uint16_t) atoi(argv[3]);
  const uint8_t scale = (uint8_t) atoi(argv[4]);
  const uint8_t effect = (uint8_t) atoi(argv[5]);
  const uint8_t align = (uint8_t) atoi(argv[6]);
  const uint8_t speed = (uint8_t) atoi(argv[7]);
  const uint32_t seed = (uint32_t) strtoul(argv[8], nullptr, 0);
  std::string text = argv[9];

  TFLedInk ink = tfled_render_text(text, scale, 255, 0, 0);
  auto image = tfled_build_text_image(ink, w, h, effect, align, speed, 100, 60, seed);

  FILE *f = fopen(argv[1], "wb");
  if (f == nullptr) {
    perror("fopen");
    return 1;
  }
  fwrite(image.data(), 1, image.size(), f);
  fclose(f);
  return 0;
}
