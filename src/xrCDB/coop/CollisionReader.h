#pragma once
#include "../CollisionLevelLoader.h"

namespace CDB
{
inline void LoadCollision(MODEL& model, Fbox& bounds, IReader* reader, build_callback* callback, u64 openStart = 0)
{
    LevelLoader load{{openStart, collision_load::Start()}};
    hdrCFORM header;
    reader->r(&header, sizeof(header));
    R_ASSERT(CFORM_CURRENT_VERSION == header.version);
    bounds.set(header.aabb);
    g_SpatialSpace->initialize(bounds);
    g_SpatialSpacePhysic->initialize(bounds);
    g_SpatialSpaceLights->initialize(bounds);

    // Copy and remap while the reader is alive. Only the owned geometry reaches the worker.
    auto* vertices = (Fvector*)reader->pointer();
    auto* triangles = reinterpret_cast<TRI*>(vertices + header.vertcount);
    load.Copy(model, vertices, header.vertcount, triangles, header.facecount, callback);
    FS.r_close(reader);
    load.Queue(model);
}

inline void LoadCollision(MODEL& model, Fbox& bounds, LPCSTR path, LPCSTR name, build_callback* callback)
{
    const u64 openStart = collision_load::Start();
    IReader* reader = FS.r_open(path, name);
    R_ASSERT(reader);
    LoadCollision(model, bounds, reader, callback, openStart);
}
}
