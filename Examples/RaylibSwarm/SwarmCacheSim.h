#pragma once

#include <stdint.h>

// CacheSim calls for the swarm example. CacheSim.h includes Windows.h, whose names
// (Rectangle, CloseWindow, DrawText ...) collide with raylib.h, so the two headers stay in
// separate source files.
namespace SwarmCacheSim
{
  bool Init(const char* model);
  void MapThisThread(int core);
  void TrackAlloc(const void* ptr, uint64_t size, const char* tag);
  void TrackFree(const void* ptr);
  void SetOutputFile(const char* path);
  void Start();
  void End();
  const char* LastCaptureFile();
}
