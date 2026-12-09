#pragma once

namespace CDB
{
class MODEL;

// Nonblocking QPC sample after publication of this level's collision tree.
// Zero means unknown, including copies begun before or at the screen boundary.
u64 TravelCollisionReady(const MODEL& model, u64 after);

// Synchronous level shader table, from before open through chunk close.
// Includes cache lookups and material requests. Deferred uploads may follow.
struct ShaderTableTimes { u64 begin{}, end{}; };
bool BeginShaderTable(MODEL& model);
void EndShaderTable(MODEL& model);
ShaderTableTimes TravelShaderTable(const MODEL& model, u64 after);

// Both geometry streams have closed. This says nothing about GPU completion,
// the collision worker, visual objects or texture residency.
void RecordGeometryFiles(MODEL& model);
u64 TravelGeometryFiles(const MODEL& model, u64 after);

// LoadVisuals returned and its outer fsL_VISUALS chunk closed. The loader
// stops at the first missing index. Details, sectors and textures can follow.
void RecordVisualsChunk(MODEL& model);
u64 TravelVisualsChunk(const MODEL& model, u64 after);
}
