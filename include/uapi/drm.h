// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// The DRM/KMS ioctl interface, as Linux defines it: the numbers and the
// layouts libdrm, Mesa and every compositor are compiled against. Each struct
// here is that layout, field for field and byte for byte -- a fact about the
// ABI, written out with fixed-width types so its size cannot drift. The
// _Static_asserts at the end pin the sizes the ioctl numbers encode.
//
// Implemented by kernel/dev/drm.c: docs/architecture/drm.md.

#include "core/types.h"

// Linux's major number for DRM nodes, which stat() reports.
#define DRM_LINUX_MAJOR  226

// ioctl request numbers: 'd', a number, a direction and a size.
#define DRM_IOC_TYPE(r)  (((r) >> 8) & 0xff)
#define DRM_IOC_NR(r)    ((r) & 0xff)
#define DRM_IOC_SIZE(r)  (((r) >> 16) & 0x3fff)
#define DRM_IOC_DIR(r)   (((uint)(r) >> 30) & 3)
#define DRM_IOC_WRITE    1          // user to kernel
#define DRM_IOC_READ     2          // kernel to user

// Numbers (the low byte of the request).
#define DRM_NR_VERSION            0x00
#define DRM_NR_GET_UNIQUE         0x01
#define DRM_NR_GET_MAGIC          0x02
#define DRM_NR_GEM_CLOSE          0x09
#define DRM_NR_GET_CAP            0x0c
#define DRM_NR_SET_CLIENT_CAP     0x0d
#define DRM_NR_AUTH_MAGIC         0x11
#define DRM_NR_SET_MASTER         0x1e
#define DRM_NR_DROP_MASTER        0x1f
#define DRM_NR_PRIME_HANDLE_TO_FD 0x2d
#define DRM_NR_PRIME_FD_TO_HANDLE 0x2e
#define DRM_NR_WAIT_VBLANK        0x3a
#define DRM_NR_MODE_GETRESOURCES  0xa0
#define DRM_NR_MODE_GETCRTC       0xa1
#define DRM_NR_MODE_SETCRTC       0xa2
#define DRM_NR_MODE_CURSOR        0xa3
#define DRM_NR_MODE_GETGAMMA      0xa4
#define DRM_NR_MODE_SETGAMMA      0xa5
#define DRM_NR_MODE_GETENCODER    0xa6
#define DRM_NR_MODE_GETCONNECTOR  0xa7
#define DRM_NR_MODE_GETPROPERTY   0xaa
#define DRM_NR_MODE_SETPROPERTY   0xab
#define DRM_NR_MODE_GETPROPBLOB   0xac
#define DRM_NR_MODE_GETFB         0xad
#define DRM_NR_MODE_ADDFB         0xae
#define DRM_NR_MODE_RMFB          0xaf
#define DRM_NR_MODE_PAGE_FLIP     0xb0
#define DRM_NR_MODE_DIRTYFB       0xb1
#define DRM_NR_MODE_CREATE_DUMB   0xb2
#define DRM_NR_MODE_MAP_DUMB      0xb3
#define DRM_NR_MODE_DESTROY_DUMB  0xb4
#define DRM_NR_MODE_GETPLANERESOURCES 0xb5
#define DRM_NR_MODE_GETPLANE      0xb6
#define DRM_NR_MODE_SETPLANE      0xb7
#define DRM_NR_MODE_ADDFB2        0xb8
#define DRM_NR_MODE_OBJ_GETPROPERTIES 0xb9
#define DRM_NR_MODE_OBJ_SETPROPERTY   0xba
#define DRM_NR_MODE_CURSOR2       0xbb
#define DRM_NR_MODE_ATOMIC        0xbc
#define DRM_NR_MODE_CREATEPROPBLOB  0xbd
#define DRM_NR_MODE_DESTROYPROPBLOB 0xbe
#define DRM_NR_MODE_CREATE_LEASE  0xc6
#define DRM_NR_MODE_GETFB2        0xce
#define DRM_NR_MODE_CLOSEFB       0xd0

// GET_CAP and SET_CLIENT_CAP.
#define DRM_CAP_DUMB_BUFFER          0x1
#define DRM_CAP_VBLANK_HIGH_CRTC     0x2
#define DRM_CAP_DUMB_PREFERRED_DEPTH 0x3
#define DRM_CAP_DUMB_PREFER_SHADOW   0x4
#define DRM_CAP_PRIME                0x5
#define DRM_CAP_TIMESTAMP_MONOTONIC  0x6
#define DRM_CAP_ASYNC_PAGE_FLIP      0x7
#define DRM_CAP_CURSOR_WIDTH         0x8
#define DRM_CAP_CURSOR_HEIGHT        0x9
#define DRM_CAP_ADDFB2_MODIFIERS     0x10
#define DRM_CAP_PAGE_FLIP_TARGET     0x11
#define DRM_CAP_CRTC_IN_VBLANK_EVENT 0x12
#define DRM_CAP_SYNCOBJ              0x13
#define DRM_CAP_SYNCOBJ_TIMELINE     0x14
#define DRM_CLIENT_CAP_STEREO_3D            1
#define DRM_CLIENT_CAP_UNIVERSAL_PLANES     2
#define DRM_CLIENT_CAP_ATOMIC               3
#define DRM_CLIENT_CAP_ASPECT_RATIO         4
#define DRM_CLIENT_CAP_WRITEBACK_CONNECTORS 5

// Object types, as OBJ_GETPROPERTIES names them.
#define DRM_MODE_OBJECT_CRTC      0xccccccccu
#define DRM_MODE_OBJECT_CONNECTOR 0xc0c0c0c0u
#define DRM_MODE_OBJECT_ENCODER   0xe0e0e0e0u
#define DRM_MODE_OBJECT_PLANE     0xeeeeeeeeu
#define DRM_MODE_OBJECT_FB        0xfbfbfbfbu
#define DRM_MODE_OBJECT_ANY       0

#define DRM_MODE_PROP_RANGE     (1 << 1)
#define DRM_MODE_PROP_IMMUTABLE (1 << 2)
#define DRM_MODE_PROP_ENUM      (1 << 3)

#define DRM_MODE_CONNECTOR_VIRTUAL 15
#define DRM_MODE_ENCODER_VIRTUAL   5
#define DRM_MODE_CONNECTED         1
#define DRM_MODE_SUBPIXEL_UNKNOWN  1
#define DRM_MODE_TYPE_PREFERRED    (1 << 3)
#define DRM_MODE_TYPE_DRIVER       (1 << 6)
#define DRM_PLANE_TYPE_PRIMARY     1

#define DRM_MODE_PAGE_FLIP_EVENT   0x01
#define DRM_MODE_PAGE_FLIP_ASYNC   0x02

#define DRM_EVENT_VBLANK         0x01
#define DRM_EVENT_FLIP_COMPLETE  0x02

#define DRM_VBLANK_RELATIVE  0x00000001
#define DRM_VBLANK_EVENT     0x04000000

// fourcc codes: four characters, little-endian.
#define DRM_FOURCC(a, b, c, d) ((uint)(a) | (uint)(b) << 8 | (uint)(c) << 16 | (uint)(d) << 24)
#define DRM_FORMAT_XRGB8888 DRM_FOURCC('X', 'R', '2', '4')
#define DRM_FORMAT_ARGB8888 DRM_FOURCC('A', 'R', '2', '4')

struct drm_version {
  int    version_major, version_minor, version_patchlevel;
  int    pad;
  uint64 name_len;  uint64 name;
  uint64 date_len;  uint64 date;
  uint64 desc_len;  uint64 desc;
};

struct drm_unique { uint64 unique_len; uint64 unique; };
struct drm_auth { uint magic; };
struct drm_get_cap { uint64 capability, value; };
struct drm_set_client_cap { uint64 capability, value; };
struct drm_gem_close { uint handle, pad; };
struct drm_prime_handle { uint handle, flags; int fd; };

struct drm_mode_modeinfo {
  uint   clock;
  ushort hdisplay, hsync_start, hsync_end, htotal, hskew;
  ushort vdisplay, vsync_start, vsync_end, vtotal, vscan;
  uint   vrefresh, flags, type;
  char   name[32];
};

struct drm_mode_card_res {
  uint64 fb_id_ptr, crtc_id_ptr, connector_id_ptr, encoder_id_ptr;
  uint   count_fbs, count_crtcs, count_connectors, count_encoders;
  uint   min_width, max_width, min_height, max_height;
};

struct drm_mode_crtc {
  uint64 set_connectors_ptr;
  uint   count_connectors, crtc_id, fb_id, x, y, gamma_size, mode_valid;
  struct drm_mode_modeinfo mode;
};

struct drm_mode_get_encoder {
  uint encoder_id, encoder_type, crtc_id, possible_crtcs, possible_clones;
};

struct drm_mode_get_connector {
  uint64 encoders_ptr, modes_ptr, props_ptr, prop_values_ptr;
  uint   count_modes, count_props, count_encoders;
  uint   encoder_id, connector_id, connector_type, connector_type_id;
  uint   connection, mm_width, mm_height, subpixel, pad;
};

struct drm_mode_property_enum { uint64 value; char name[32]; };

struct drm_mode_get_property {
  uint64 values_ptr, enum_blob_ptr;
  uint   prop_id, flags;
  char   name[32];
  uint   count_values, count_enum_blobs;
};

struct drm_mode_connector_set_property { uint64 value; uint prop_id, connector_id; };

struct drm_mode_obj_get_properties {
  uint64 props_ptr, prop_values_ptr;
  uint   count_props, obj_id, obj_type, pad;
};

struct drm_mode_obj_set_property { uint64 value; uint prop_id, obj_id, obj_type, pad; };

struct drm_mode_get_blob { uint blob_id, length; uint64 data; };

struct drm_mode_fb_cmd {
  uint fb_id, width, height, pitch, bpp, depth, handle;
};

struct drm_mode_fb_cmd2 {
  uint   fb_id, width, height, pixel_format, flags;
  uint   handles[4], pitches[4], offsets[4];
  uint64 modifier[4];
};

struct drm_mode_crtc_page_flip {
  uint   crtc_id, fb_id, flags, reserved;
  uint64 user_data;
};

struct drm_clip_rect { ushort x1, y1, x2, y2; };

struct drm_mode_fb_dirty_cmd {
  uint   fb_id, flags, color, num_clips;
  uint64 clips_ptr;
};

struct drm_mode_create_dumb {
  uint   height, width, bpp, flags;
  uint   handle, pitch;
  uint64 size;
};

struct drm_mode_map_dumb { uint handle, pad; uint64 offset; };
struct drm_mode_destroy_dumb { uint handle; };

struct drm_mode_get_plane_res { uint64 plane_id_ptr; uint count_planes, pad; };

struct drm_mode_get_plane {
  uint   plane_id, crtc_id, fb_id, possible_crtcs, gamma_size, count_format_types;
  uint64 format_type_ptr;
};

struct drm_mode_set_plane {
  uint plane_id, crtc_id, fb_id, flags;
  int  crtc_x, crtc_y;
  uint crtc_w, crtc_h;
  uint src_x, src_y, src_h, src_w;
};

struct drm_mode_cursor {
  uint flags, crtc_id;
  int  x, y;
  uint width, height, handle;
};

struct drm_mode_cursor2 {
  uint flags, crtc_id;
  int  x, y;
  uint width, height, handle;
  int  hot_x, hot_y;
};
#define DRM_MODE_CURSOR_BO   0x01
#define DRM_MODE_CURSOR_MOVE 0x02

struct drm_mode_crtc_lut { uint crtc_id, gamma_size; uint64 red, green, blue; };

struct drm_wait_vblank_request { uint type, sequence; uint64 signal; };
struct drm_wait_vblank_reply { uint type, sequence; long tval_sec, tval_usec; };

struct drm_mode_create_lease {
  uint64 object_ids;
  uint   object_count, flags, lessee_id, fd;
};

// What read() on the device returns: a header, then the event.
struct drm_event { uint type, length; };
struct drm_event_vblank {
  struct drm_event base;
  uint64 user_data;
  uint   tv_sec, tv_usec, sequence, crtc_id;
};

_Static_assert(sizeof(struct drm_version) == 64, "drm_version");
_Static_assert(sizeof(struct drm_mode_modeinfo) == 68, "drm_mode_modeinfo");
_Static_assert(sizeof(struct drm_mode_card_res) == 64, "drm_mode_card_res");
_Static_assert(sizeof(struct drm_mode_crtc) == 104, "drm_mode_crtc");
_Static_assert(sizeof(struct drm_mode_get_encoder) == 20, "drm_mode_get_encoder");
_Static_assert(sizeof(struct drm_mode_get_connector) == 80, "drm_mode_get_connector");
_Static_assert(sizeof(struct drm_mode_get_property) == 64, "drm_mode_get_property");
_Static_assert(sizeof(struct drm_mode_obj_get_properties) == 32, "drm_mode_obj_get_properties");
_Static_assert(sizeof(struct drm_mode_fb_cmd) == 28, "drm_mode_fb_cmd");
_Static_assert(sizeof(struct drm_mode_fb_cmd2) == 104, "drm_mode_fb_cmd2");
_Static_assert(sizeof(struct drm_mode_crtc_page_flip) == 24, "drm_mode_crtc_page_flip");
_Static_assert(sizeof(struct drm_mode_fb_dirty_cmd) == 24, "drm_mode_fb_dirty_cmd");
_Static_assert(sizeof(struct drm_mode_create_dumb) == 32, "drm_mode_create_dumb");
_Static_assert(sizeof(struct drm_mode_map_dumb) == 16, "drm_mode_map_dumb");
_Static_assert(sizeof(struct drm_mode_get_plane) == 32, "drm_mode_get_plane");
_Static_assert(sizeof(struct drm_mode_set_plane) == 48, "drm_mode_set_plane");
_Static_assert(sizeof(struct drm_mode_cursor) == 28, "drm_mode_cursor");
_Static_assert(sizeof(struct drm_event_vblank) == 32, "drm_event_vblank");
_Static_assert(sizeof(struct drm_mode_create_lease) == 24, "drm_mode_create_lease");
_Static_assert(sizeof(struct drm_wait_vblank_request) == 16, "drm_wait_vblank_request");
