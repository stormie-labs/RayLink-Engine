#ifndef S3DS_BUS_SELECT_H
#define S3DS_BUS_SELECT_H

// 3DSS sets this lane to 1 on an exe with the shader bus, an older exe never binds it and it reads 0
uniform float4 bus_s3ds_ready;
#define S3DS_BUS (bus_s3ds_ready.x > 0.5)

// Lanes that keep the layout of the 3DSS console values, each file declares the constants it reads
#define S3DS_OPTICS (S3DS_BUS ? bus_s3ds_optics : s3ds_param_1)
#define S3DS_LENS (S3DS_BUS ? bus_s3ds_lens : s3ds_param_2)
#define S3DS_IMAGE (S3DS_BUS ? bus_s3ds_image : s3ds_param_3)
#define S3DS_MARK_COLOR (S3DS_BUS ? bus_s3ds_mark.rgb : markswitch_color.rgb)
#define S3DS_MARK_CURRENT (S3DS_BUS ? bus_s3ds_marks.x : markswitch_current.x)
#define S3DS_MARK_COUNT (S3DS_BUS ? bus_s3ds_marks.y : markswitch_count.x)

// A secondary (canted) red dot's own marks (user, Nov 22: separate canted lanes; OWC's secondary red dot
// child). Without the bus it reads the main mark values, as before.
#define S3DS_CANTED_MARK_CURRENT (S3DS_BUS ? bus_s3ds_canted_marks.x : markswitch_current.x)
#define S3DS_CANTED_MARK_COUNT (S3DS_BUS ? bus_s3ds_canted_marks.y : markswitch_count.x)

#endif
