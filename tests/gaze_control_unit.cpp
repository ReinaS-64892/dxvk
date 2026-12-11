#include "../src/dxvk/dxvk_gaze_control.h"
#include "../src/dxvk/dxvk_gaze_map.h"
#include <cassert>

int main() {
  using namespace dxvk;
  using namespace gaze_control;
  Packet packet = {{Magic, Version, sizeof(Packet), 1, (1u << Enabled) | (1u << FullArea)}};
  packet.words[5 + Enabled] = 1;
  const float area = 45.0f;
  std::memcpy(&packet.words[5 + FullArea], &area, sizeof(area));
  Settings settings;
  assert(!snapshot(&packet, settings));
  packet.words[3] = 2;
  assert(snapshot(&packet, settings));
  assert(settings.number(Enabled, 0) == 1);
  assert(settings.real(FullArea, -1) == 45.0f);
  assert(settings.real(MidArea, -1) == -1.0f);

  packet.words[5 + FullArea] = 0x7fc00000;
  assert(!snapshot(&packet, settings));
  assert(settings.real(FullArea, -1) == 45.0f);
  packet.words[4] = 1u << Width;
  packet.words[5 + Width] = 1200;
  assert(!snapshot(&packet, settings));
  packet.words[4] |= 1u << Height;
  packet.words[5 + Height] = 1000;
  assert(snapshot(&packet, settings));
  assert(settings.number(Width, 0) == 1200);
  assert(settings.number(Height, 0) == 1000);
  packet.words[4] = 0;
  assert(snapshot(&packet, settings));
  assert(settings.number(Enabled, 0) == 0);

  GazeMapRequest before, after;
  after.settingsRevision = 1;
  assert(!before.sameMap(after));
}
