#include "SwarmCacheSim.h"
#include "CacheSim/CacheProfiles.h"
#include "CacheSim/CacheSim.h"

namespace
{
  CacheSim::DynamicLoader s_CacheSim;
}

namespace SwarmCacheSim
{
  bool Init(const char* model)
  {
    if (!s_CacheSim.Init())
      return false;
    if (!s_CacheSim.SetCacheModel(model))
    {
      fprintf(stderr, "Unknown model %s. The models are:\n", model);
      CacheSim::PrintCacheProfiles(stderr);
      return false;
    }
    return true;
  }

  void MapThisThread(int core)
  {
    s_CacheSim.SetThreadCoreMapping(s_CacheSim.GetCurrentThreadId(), core);
  }

  void TrackAlloc(const void* ptr, uint64_t size, const char* tag)
  {
    s_CacheSim.TrackAlloc(ptr, size, tag);
  }

  void TrackFree(const void* ptr)
  {
    s_CacheSim.TrackFree(ptr);
  }

  void SetOutputFile(const char* path)
  {
    s_CacheSim.SetOutputFile(path);
  }

  void Start()
  {
    s_CacheSim.Start();
  }

  void End()
  {
    s_CacheSim.End();
  }

  const char* LastCaptureFile()
  {
    return s_CacheSim.GetLastCaptureFile();
  }
}
