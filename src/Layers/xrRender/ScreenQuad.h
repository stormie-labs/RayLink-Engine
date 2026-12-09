#pragma once

// Keep this on the stack for one phase. Viewport changes leave the quad intact,
// but a stream discard invalidates every earlier offset.
class ScreenQuad
{
public:
	ScreenQuad(float w, float h, u32 color, u32 stride, float left = 0.f, float top = 0.f)
		: width_(w), height_(h), color_(color), stride_(stride), left_(left), top_(top)
	{
	}

	u32 Upload(float u = 1.f, float v = 1.f)
	{
#ifdef RAYLINK_DX12
		if (valid_ && generation_ == RCache.Vertex.DiscardID() && u_ == u && v_ == v)
			return offset_;
#endif
		u32 base = 0;
		auto* vertices = static_cast<FVF::TL*>(RCache.Vertex.Lock(4, stride_, base));
		vertices[0].set(0, height_, EPS_S, 1.f, color_, left_, v);
		vertices[1].set(0, 0, EPS_S, 1.f, color_, left_, top_);
		vertices[2].set(width_, height_, EPS_S, 1.f, color_, u, v);
		vertices[3].set(width_, 0, EPS_S, 1.f, color_, u, top_);
		RCache.Vertex.Unlock(4, stride_);
#ifdef RAYLINK_DX12
		generation_ = RCache.Vertex.DiscardID();
		offset_ = base;
		u_ = u;
		v_ = v;
		valid_ = true;
#endif
		return base;
	}

private:
	const float width_, height_;
	const u32 color_, stride_;
	const float left_, top_;
#ifdef RAYLINK_DX12
	bool valid_ = false;
	u32 generation_ = 0, offset_ = 0;
	float u_ = 0.f, v_ = 0.f;
#endif
};
