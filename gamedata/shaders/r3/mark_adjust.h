#define MARK_ADJUST 1

#include "s3ds_bus_select.h"

uniform float4 markswitch_current;
uniform float4 markswitch_count;
uniform float4 bus_s3ds_marks;

int mark_sides()
{
	int sides = 1;
	while (sides * sides < int(S3DS_MARK_COUNT))
	{
		sides += 1;
	}
	
	return sides;
}

float2 mark_adjust(float2 pos)
{
	int sides = mark_sides();
	
	float d_x = int(S3DS_MARK_CURRENT) % sides;
	float d_y = int(S3DS_MARK_CURRENT) / sides;
	
	float p_x = clamp(d_x + pos.x, d_x, d_x + 1) / sides;
	float p_y = clamp(d_y + pos.y, d_y, d_y + 1) / sides;
	
	return float2(p_x, p_y);
}
