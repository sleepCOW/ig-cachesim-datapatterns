// RaylibSwarm.cpp - a swarm of agents in three data layouts, with CacheSim captures of one frame.
//
// The same simulation runs on one of three layouts of the agent data:
//   aos    one 128-byte struct for each agent (position, velocity, color, health, name, inventory ...)
//   soa    one array for each field
//   split  a 16-byte hot struct (position, velocity) and a cold struct for the rest
// The update integrates the movement, builds a spatial grid and pushes apart the agents in each cell.
// Only the update is captured, not the rendering.
//
// Keys: 1 / 2 / 3 select the layout, C captures the next update, +/- change the agent count.
// Command line:
//   RaylibSwarm [--layout aos|soa|split] [--agents N] [--model <name>]
//               [--headless --frames N --capture-frame K --output file.csim]
// --headless runs without a window: it simulates N frames and captures frame K.

#include "SwarmCacheSim.h"
#include "CacheSim/CacheProfiles.h"
#include "raylib.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>

#if defined(_MSC_VER)
#define NOINLINE __declspec(noinline)
#else
#define NOINLINE __attribute__((noinline))
#endif

namespace
{
  constexpr float kWorldWidth = 1280.0f;
  constexpr float kWorldHeight = 720.0f;
  constexpr float kCellSize = 16.0f;
  constexpr float kRadius = 3.0f;

  enum Layout { kAoS = 0, kSoA = 1, kSplit = 2 };
  const char* kLayoutNames[] = { "aos", "soa", "split" };

  /// A typical game object: everything about the agent in one struct.
  struct alignas(64) AgentFat
  {
    float    m_PosX, m_PosY;          // Hot: the update reads and writes these 16 bytes.
    float    m_VelX, m_VelY;
    Color    m_Color;
    float    m_Health;
    float    m_Armor;
    int32_t  m_Team;
    char     m_Name[24];
    float    m_Inventory[12];
    uint32_t m_Flags;
    uint32_t m_Padding[3];
  };
  static_assert(sizeof(AgentFat) == 128, "two lines for each agent");

  struct AgentHot
  {
    float m_PosX, m_PosY, m_VelX, m_VelY;
  };

  struct AgentCold
  {
    Color    m_Color;
    float    m_Health;
    float    m_Armor;
    int32_t  m_Team;
    char     m_Name[24];
    float    m_Inventory[12];
    uint32_t m_Flags;
  };

  struct World
  {
    Layout m_Layout = kAoS;
    int    m_Count = 0;

    std::vector<AgentFat>  m_Fat;
    std::vector<float>     m_PosX, m_PosY, m_VelX, m_VelY;
    std::vector<Color>     m_Colors;
    std::vector<AgentHot>  m_Hot;
    std::vector<AgentCold> m_Cold;

    int              m_GridW = 0, m_GridH = 0;
    std::vector<int> m_CellStart;    // Index of the first agent of each cell in m_CellAgents.
    std::vector<int> m_CellCount;
    std::vector<int> m_CellAgents;   // Agent indices, sorted by cell.
  };

  uint32_t s_Random = 12345;
  float RandomFloat(float lo, float hi)
  {
    s_Random = s_Random * 1664525u + 1013904223u;
    return lo + (hi - lo) * float(s_Random >> 8) / float(1u << 24);
  }

  void Reset(World& w, int count)
  {
    w.m_Count = count;
    w.m_Fat.assign(count, AgentFat());
    w.m_PosX.resize(count); w.m_PosY.resize(count); w.m_VelX.resize(count); w.m_VelY.resize(count);
    w.m_Colors.resize(count);
    w.m_Hot.resize(count);
    w.m_Cold.resize(count);
    for (int i = 0; i < count; ++i)
    {
      const float x = RandomFloat(0, kWorldWidth), y = RandomFloat(0, kWorldHeight);
      const float angle = RandomFloat(0, 6.2831853f), speed = RandomFloat(20, 90);
      const Color c = { (unsigned char)RandomFloat(80, 255), (unsigned char)RandomFloat(80, 255), 220, 255 };
      AgentFat& f = w.m_Fat[i];
      f.m_PosX = x; f.m_PosY = y; f.m_VelX = cosf(angle) * speed; f.m_VelY = sinf(angle) * speed;
      f.m_Color = c; f.m_Health = 100; f.m_Team = i & 3;
      snprintf(f.m_Name, sizeof f.m_Name, "agent_%d", i);
      w.m_PosX[i] = x; w.m_PosY[i] = y; w.m_VelX[i] = f.m_VelX; w.m_VelY[i] = f.m_VelY; w.m_Colors[i] = c;
      w.m_Hot[i] = { x, y, f.m_VelX, f.m_VelY };
      w.m_Cold[i].m_Color = c;
      w.m_Cold[i].m_Health = 100;
    }
    w.m_GridW = int(kWorldWidth / kCellSize) + 1;
    w.m_GridH = int(kWorldHeight / kCellSize) + 1;
    w.m_CellStart.assign(w.m_GridW * w.m_GridH, 0);
    w.m_CellCount.assign(w.m_GridW * w.m_GridH, 0);
    w.m_CellAgents.assign(count, 0);
  }

  inline void Bounce(float& p, float& v, float limit)
  {
    if (p < 0) { p = -p; v = -v; }
    if (p > limit) { p = 2 * limit - p; v = -v; }
  }

  // ---- Integration: the same math on three layouts ------------------------------------------------

  NOINLINE void IntegrateAoS(World& w, float dt)
  {
    for (AgentFat& a : w.m_Fat)
    {
      a.m_PosX += a.m_VelX * dt;
      a.m_PosY += a.m_VelY * dt;
      Bounce(a.m_PosX, a.m_VelX, kWorldWidth);
      Bounce(a.m_PosY, a.m_VelY, kWorldHeight);
    }
  }

  NOINLINE void IntegrateSoA(World& w, float dt)
  {
    float* px = w.m_PosX.data(); float* py = w.m_PosY.data();
    float* vx = w.m_VelX.data(); float* vy = w.m_VelY.data();
    for (int i = 0; i < w.m_Count; ++i)
    {
      px[i] += vx[i] * dt;
      py[i] += vy[i] * dt;
      Bounce(px[i], vx[i], kWorldWidth);
      Bounce(py[i], vy[i], kWorldHeight);
    }
  }

  NOINLINE void IntegrateSplit(World& w, float dt)
  {
    for (AgentHot& a : w.m_Hot)
    {
      a.m_PosX += a.m_VelX * dt;
      a.m_PosY += a.m_VelY * dt;
      Bounce(a.m_PosX, a.m_VelX, kWorldWidth);
      Bounce(a.m_PosY, a.m_VelY, kWorldHeight);
    }
  }

  // ---- Accessors that hide the layout from the grid code --------------------------------------------

  inline float PosX(const World& w, int i) { return w.m_Layout == kAoS ? w.m_Fat[i].m_PosX : w.m_Layout == kSoA ? w.m_PosX[i] : w.m_Hot[i].m_PosX; }
  inline float PosY(const World& w, int i) { return w.m_Layout == kAoS ? w.m_Fat[i].m_PosY : w.m_Layout == kSoA ? w.m_PosY[i] : w.m_Hot[i].m_PosY; }

  inline void Push(World& w, int i, float dx, float dy)
  {
    if (w.m_Layout == kAoS) { w.m_Fat[i].m_VelX += dx; w.m_Fat[i].m_VelY += dy; }
    else if (w.m_Layout == kSoA) { w.m_VelX[i] += dx; w.m_VelY[i] += dy; }
    else { w.m_Hot[i].m_VelX += dx; w.m_Hot[i].m_VelY += dy; }
  }

  inline int CellOf(const World& w, float x, float y)
  {
    int cx = int(x / kCellSize), cy = int(y / kCellSize);
    cx = cx < 0 ? 0 : cx >= w.m_GridW ? w.m_GridW - 1 : cx;
    cy = cy < 0 ? 0 : cy >= w.m_GridH ? w.m_GridH - 1 : cy;
    return cy * w.m_GridW + cx;
  }

  /// Counting sort of the agents by grid cell.
  NOINLINE void BuildGrid(World& w)
  {
    std::fill(w.m_CellCount.begin(), w.m_CellCount.end(), 0);
    for (int i = 0; i < w.m_Count; ++i)
      ++w.m_CellCount[CellOf(w, PosX(w, i), PosY(w, i))];
    int start = 0;
    for (size_t c = 0; c < w.m_CellCount.size(); ++c)
    {
      w.m_CellStart[c] = start;
      start += w.m_CellCount[c];
      w.m_CellCount[c] = 0;
    }
    for (int i = 0; i < w.m_Count; ++i)
    {
      const int c = CellOf(w, PosX(w, i), PosY(w, i));
      w.m_CellAgents[w.m_CellStart[c] + w.m_CellCount[c]++] = i;
    }
  }

  /// Pushes apart the agents of one cell. The number of agents per cell varies, so the data that
  /// one call touches varies too: see the per-call view of the report.
  NOINLINE void ResolveCell(World& w, int cell)
  {
    const int* agents = &w.m_CellAgents[w.m_CellStart[cell]];
    const int n = w.m_CellCount[cell];
    for (int a = 0; a < n; ++a)
    {
      const int i = agents[a];
      const float xi = PosX(w, i), yi = PosY(w, i);
      for (int b = a + 1; b < n; ++b)
      {
        const int j = agents[b];
        const float dx = xi - PosX(w, j), dy = yi - PosY(w, j);
        const float d2 = dx * dx + dy * dy;
        if (d2 > 0.0001f && d2 < 4 * kRadius * kRadius)
        {
          const float k = 2.0f / d2;
          Push(w, i, dx * k, dy * k);
          Push(w, j, -dx * k, -dy * k);
        }
      }
    }
  }

  NOINLINE void SeparateAgents(World& w)
  {
    for (int cell = 0; cell < int(w.m_CellCount.size()); ++cell)
    {
      if (w.m_CellCount[cell] > 1)
        ResolveCell(w, cell);
    }
  }

  NOINLINE void UpdateWorld(World& w, float dt)
  {
    switch (w.m_Layout)
    {
    case kAoS:   IntegrateAoS(w, dt); break;
    case kSoA:   IntegrateSoA(w, dt); break;
    case kSplit: IntegrateSplit(w, dt); break;
    }
    BuildGrid(w);
    SeparateAgents(w);
  }

  void TrackAllocations(const World& w)
  {
    auto track = [&](const auto& v, const char* tag) { SwarmCacheSim::TrackAlloc(v.data(), v.size() * sizeof(v[0]), tag); };
    track(w.m_Fat, "Agents (fat AoS)");
    track(w.m_PosX, "Position X (SoA)");
    track(w.m_PosY, "Position Y (SoA)");
    track(w.m_VelX, "Velocity X (SoA)");
    track(w.m_VelY, "Velocity Y (SoA)");
    track(w.m_Hot, "Agents hot (split)");
    track(w.m_Cold, "Agents cold (split)");
    track(w.m_CellStart, "Grid cell start");
    track(w.m_CellCount, "Grid cell count");
    track(w.m_CellAgents, "Grid cell agents");
  }

  void UntrackAllocations(const World& w)
  {
    const void* pointers[] = { w.m_Fat.data(), w.m_PosX.data(), w.m_PosY.data(), w.m_VelX.data(), w.m_VelY.data(), w.m_Hot.data(),
                               w.m_Cold.data(), w.m_CellStart.data(), w.m_CellCount.data(), w.m_CellAgents.data() };
    for (const void* p : pointers)
      SwarmCacheSim::TrackFree(p);
  }

  std::string Capture(World& w, float dt, const std::string& output)
  {
    SwarmCacheSim::SetOutputFile(output.c_str());
    SwarmCacheSim::Start();
    UpdateWorld(w, dt);
    SwarmCacheSim::End();
    return SwarmCacheSim::LastCaptureFile();
  }

  void WriteExpectations(const std::string& capture, Layout layout)
  {
    // Integration reads and writes 16 bytes of each agent: one 64-byte line of the fat struct
    // (25 %), or every byte of the hot arrays (100 %).
    FILE* f = fopen((capture + ".expected.json").c_str(), "w");
    if (!f)
      return;
    const char* name = layout == kAoS ? "IntegrateAoS" : layout == kSoA ? "IntegrateSoA" : "IntegrateSplit";
    const double lo = layout == kAoS ? 0.23 : 0.97;
    const double hi = layout == kAoS ? 0.27 : 1.0;
    fprintf(f, "{\n  \"metric\": \"memory_fill_utilization\",\n  \"functions\": {\n    \"%s\": [%.3f, %.3f]\n  }\n}\n", name, lo, hi);
    fclose(f);
  }
}

int main(int argc, char* argv[])
{
  Layout layout = kAoS;
  int agents = 6000;
  const char* model = CacheSim::GetCacheProfile(CacheSim::kDefaultCachePreset).m_Name;
  bool headless = false;
  int frames = 30, capture_frame = 20;
  std::string output;

  for (int i = 1; i < argc; ++i)
  {
    auto next = [&]() -> const char* { return i + 1 < argc ? argv[++i] : ""; };
    if (!strcmp(argv[i], "--layout"))
    {
      const char* v = next();
      layout = !strcmp(v, "soa") ? kSoA : !strcmp(v, "split") ? kSplit : kAoS;
    }
    else if (!strcmp(argv[i], "--agents")) agents = atoi(next());
    else if (!strcmp(argv[i], "--model")) model = next();
    else if (!strcmp(argv[i], "--headless")) headless = true;
    else if (!strcmp(argv[i], "--frames")) frames = atoi(next());
    else if (!strcmp(argv[i], "--capture-frame")) capture_frame = atoi(next());
    else if (!strcmp(argv[i], "--output")) output = next();
  }

  if (!SwarmCacheSim::Init(model))
    return 1;
  SwarmCacheSim::MapThisThread(0);

  World world;
  world.m_Layout = layout;
  Reset(world, agents);
  TrackAllocations(world);
  const float dt = 1.0f / 60.0f;

  if (headless)
  {
    if (output.empty())
      output = std::string("captures/swarm_") + kLayoutNames[layout] + ".csim";
    for (int frame = 0; frame < frames; ++frame)
    {
      if (frame == capture_frame)
      {
        const std::string file = Capture(world, dt, output);
        printf("Capture: %s\n", file.c_str());
        if (!file.empty())
          WriteExpectations(file, layout);
      }
      else
      {
        UpdateWorld(world, dt);
      }
    }
    return 0;
  }

  SetConfigFlags(FLAG_VSYNC_HINT | FLAG_MSAA_4X_HINT);
  InitWindow(int(kWorldWidth), int(kWorldHeight), "CacheSim swarm");
  std::string last_capture = "none yet";
  int capture_count = 0;
  bool capture_next = false;

  while (!WindowShouldClose())
  {
    if (IsKeyPressed(KEY_ONE)) world.m_Layout = kAoS;
    if (IsKeyPressed(KEY_TWO)) world.m_Layout = kSoA;
    if (IsKeyPressed(KEY_THREE)) world.m_Layout = kSplit;
    if (IsKeyPressed(KEY_C)) capture_next = true;
    if (IsKeyPressed(KEY_EQUAL) || IsKeyPressed(KEY_KP_ADD) || IsKeyPressed(KEY_MINUS) || IsKeyPressed(KEY_KP_SUBTRACT))
    {
      const bool more = IsKeyPressed(KEY_EQUAL) || IsKeyPressed(KEY_KP_ADD);
      UntrackAllocations(world);
      const Layout keep = world.m_Layout;
      Reset(world, more ? world.m_Count * 2 : (world.m_Count / 2 > 500 ? world.m_Count / 2 : 500));
      world.m_Layout = keep;
      TrackAllocations(world);
    }

    if (capture_next)
    {
      capture_next = false;
      char name[128];
      snprintf(name, sizeof name, "captures/swarm_%s_%d.csim", kLayoutNames[world.m_Layout], ++capture_count);
      last_capture = Capture(world, dt, name);
    }
    else
    {
      UpdateWorld(world, dt);
    }

    BeginDrawing();
    ClearBackground(Color{ 18, 18, 24, 255 });
    for (int i = 0; i < world.m_Count; ++i)
    {
      const Color c = world.m_Layout == kAoS ? world.m_Fat[i].m_Color : world.m_Layout == kSoA ? world.m_Colors[i] : world.m_Cold[i].m_Color;
      DrawCircleV(Vector2{ PosX(world, i), PosY(world, i) }, kRadius, c);
    }
    DrawRectangle(0, 0, 640, 92, Color{ 0, 0, 0, 170 });
    DrawText(TextFormat("Layout: %s   Agents: %d   FPS: %d", kLayoutNames[world.m_Layout], world.m_Count, GetFPS()), 10, 8, 20, RAYWHITE);
    DrawText("1 aos   2 soa   3 split   C capture one update   +/- agents", 10, 36, 18, LIGHTGRAY);
    DrawText(TextFormat("Last capture: %s", last_capture.c_str()), 10, 62, 18, Color{ 140, 200, 255, 255 });
    EndDrawing();
  }

  CloseWindow();
  return 0;
}
