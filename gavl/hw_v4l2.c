/*****************************************************************
 * gavl - a general purpose audio/video processing library
 *
 * Copyright (c) 2001 - 2024 Members of the Gmerlin project
 * http://github.com/bplaum
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 * *****************************************************************/

#include <config.h>

#include <sys/ioctl.h>
#include <errno.h>
// #include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdlib.h>
#include <glob.h>
#include <string.h>
#include <stdio.h>
#include <sys/mman.h>

#include <poll.h>

#include <gavl/gavl.h>
#include <gavl/compression.h>
#include <gavl/metatags.h>
#include <gavl/trackinfo.h>

#include <gavl/log.h>
#define LOG_DOMAIN "v4l2"

#include <gavl/utils.h>

#include <gavl/hw_v4l2.h>


#include <hw_private.h>

/*
 *  DMA buffer support is disabled for now because
 *  my only available v4l2 sink right now is v4l4loopback, which can't that
 *  It would be *extremly* interesting for a hardware based H.264 encoder though
 */

#ifdef HAVE_DRM
#include <gavl/hw_dmabuf.h>
#else
#define DRM_FORMAT_BGR888   0
#define DRM_FORMAT_RGB888   0
#define DRM_FORMAT_BGRX8888 0
#define DRM_FORMAT_RGBX8888 0
#define DRM_FORMAT_R8       0
#define DRM_FORMAT_YUV410   0
#define DRM_FORMAT_YUV420   0
#define DRM_FORMAT_YUV422   0
#define DRM_FORMAT_YUYV     0
#define DRM_FORMAT_UYVY     0
#endif


// #define DUMP_CONTROLS
// #define DUMP_QUEUE

// #define COUNT_FRAMES



// #define MAX_BUFFERS 16 // From libavcodec

// Low-Bitrate streams from ZDF need 32 packets to get the format!

#define DECODER_NUM_PACKETS 24
#define DECODER_NUM_FRAMES  16

#define MAX_BUFFERS DECODER_NUM_PACKETS

// #define MAX_FORMAT_FRAMES 32

// #define DUMP_PACKETS
// #define DUMP_EXTRADATA

#define POLL_TIMEOUT 2000

#define DECODER_HAVE_FORMAT (1<<0)
#define DECODER_SENT_EOS    (1<<1)
#define DECODER_GOT_EOS     (1<<2)
#define DECODER_HAVE_FRAME  (1<<3)
#define OUTPUT_STREAM_ON    (1<<4)
#define CAPTURE_STREAM_ON   (1<<5)
#define DMABUF_CHECKED      (1<<6)
#define DMABUF_SUPPORTED    (1<<7)
#define GOT_LAST            (1<<8)

/* Got enough parameters fromn the compressed stream */
#define GOT_STREAM_FORMAT   (1<<9)


#define GAVL_V4L2_BUFFER_FLAG_QUEUED (1<<0)
#define GAVL_V4L2_BUFFER_FLAG_VALID  (1<<1)

static gavl_pixelformat_t * query_pixelformats(int fd, int buf_type);



static void format_gavl_to_v4l2(const gavl_video_format_t * gavl,
                                struct v4l2_format * v4l, int type);

static void format_v4l2_to_gavl(const struct v4l2_format * v4l,
                                const struct v4l2_streamparm * parm,
                                gavl_video_format_t * gavl, int type);

static void query_controls(gavl_v4l2_device_t * dev);
static void free_controls(gavl_v4l2_device_t * dev);

#ifdef DUMP_CONTROLS
static void dump_controls(gavl_v4l2_device_t * dev);
#endif

static const gavl_dictionary_t * can_export_v4l2(gavl_hw_context_t * ctx, const gavl_array_t * arr);
static int export_video_frame_v4l2(const gavl_video_format_t * vfmt, gavl_video_frame_t * src, gavl_video_frame_t * dst);

static const gavl_dictionary_t * can_export_v4l2(gavl_hw_context_t * ctx, const gavl_array_t * arr);

static void video_frame_destroy_v4l2(gavl_video_frame_t * f, int destroy_resource);

typedef struct
  {
  const char * gavl;
  int v4l2;
  } str_int_map_t;

typedef struct
  {
  int num_bufs;
  int cur_idx;
  gavl_v4l2_buffer_t * bufs;
  
  gavl_packet_t packet;

  int buf_type;
  struct v4l2_format fmt;
  struct v4l2_streamparm parm;
  
  gavl_video_format_t format;
  gavl_compression_info_t ci;

  int64_t frame_counter;

  gavl_hw_context_t * ctx;

  /* Device we belong to */
  gavl_v4l2_device_t * dev;
  
  } port_t; // Output or capture

struct gavl_v4l2_device_s
  {
  port_t output;
  port_t capture;
  
  gavl_dictionary_t dev;
  int fd;

  int64_t pts;
  gavl_timer_t * timer;
  
  int decoder_delay; // packets sent - frames read
  
  int timescale;

  gavl_packet_source_t * psrc_src;
  
  gavl_packet_source_t * psrc_priv;
  gavl_video_source_t * vsrc_priv;
  gavl_video_sink_t * vsink_priv;
  
  gavl_packet_pts_cache_t * cache;
  
  int flags;
  
  gavl_dictionary_t * s; // Stream (not owned by us)
  
  gavl_v4l2_control_t * controls;
  int num_controls;
  
  gavl_pixelformat_t * sink_pixelformats;
  gavl_array_t buffer_formats;

  gavl_dictionary_t url_vars;
  
  };

static const gavl_hw_funcs_t capture_funcs =
  {
   //    .get_image_formats      = gavl_gl_get_image_formats,
   //    .get_overlay_formats    = gavl_gl_get_overlay_formats,
   //    .video_frame_create_hw  = video_frame_create_hw_egl,
    .video_frame_destroy    = video_frame_destroy_v4l2,
   //    .video_frame_to_ram     = video_frame_to_ram_egl,
   //    .video_frame_to_hw      = video_frame_to_hw_egl,
   //    .video_format_adjust    = gavl_gl_adjust_video_format,
   //    .overlay_format_adjust  = gavl_gl_adjust_video_format,
    .can_export         = can_export_v4l2,
    .export_video_frame = export_video_frame_v4l2,
  };

#if 1
static const gavl_hw_funcs_t output_funcs =
  {
    
  };
#endif

static void video_frame_destroy_v4l2(gavl_video_frame_t * f, int destroy_resource)
  {
  /* Planes are just pointers to our internal buffers */
  f->hwctx = NULL;
  f->storage = NULL;
  gavl_video_frame_null(f);
  gavl_video_frame_destroy(f);
  }

static void buffer_to_video_frame_mmap_internal(port_t * port,
                                                gavl_v4l2_buffer_t * buf,
                                                gavl_video_frame_t * f);



/* These are called at the end of the gavl_v4l2_device_init_* functions */
static void init_capture_context(gavl_v4l2_device_t * dev)
  {
  port_t * p = &dev->capture;
  /* Set format */

  if(p->ci.id == GAVL_CODEC_ID_NONE)
    {
    p->format.hwctx = p->ctx;
    gavl_video_format_copy(&p->ctx->vfmt, &p->format);
    }
  }

static void init_output_context(gavl_v4l2_device_t * dev)
  {
  port_t * p = &dev->output;
  
  /* Set format */

  if(p->ci.id == GAVL_CODEC_ID_NONE)
    {
    p->format.hwctx = p->ctx;
    gavl_video_format_copy(&p->ctx->vfmt, &p->format);
    }
  
  } 

static void port_cleanup(port_t * port)
  {
  if(port->ctx)
    gavl_hw_ctx_destroy(port->ctx);
  if(port->bufs)
    free(port->bufs);
  
  gavl_compression_info_free(&port->ci);
  }

static const gavl_v4l2_control_t * control_by_id(const gavl_v4l2_device_t * dev, int id)
  {
  int i;
  for(i = 0; i < dev->num_controls; i++)
    {
    if(dev->controls[i].ctrl.id == id)
      return &dev->controls[i];
    }
  return NULL;
  }

static const struct v4l2_querymenu * item_by_id(const gavl_v4l2_control_t * ctrl, int id)
  {
  int i;
  for(i = 0; i < ctrl->num_menu_items; i++)
    {
    if(ctrl->menu_items[i].index + ctrl->ctrl.minimum == id)
      return &ctrl->menu_items[i];
    }
  return NULL;
  }

static int my_ioctl(int fd, int request, void * arg)
  {
  int r;
  
  do{
    r = ioctl (fd, request, arg);
  } while (-1 == r && EINTR == errno);
  
  return r;
  }

static struct
  {
  int cap_flag;
  const char * name;
  }
capabilities[] =
  {

   { V4L2_CAP_VIDEO_CAPTURE, "Capture" },                   // Is a video capture device
   { V4L2_CAP_VIDEO_OUTPUT,  "Output" },                    // Is a video output device
   { V4L2_CAP_VIDEO_OVERLAY, "Overlay" },                   // Can do video overlay
   { V4L2_CAP_VBI_CAPTURE,   "VBI Capture" },               // Is a raw VBI capture device
   { V4L2_CAP_VBI_OUTPUT,    "VBO Output" },                // Is a raw VBI output device
   { V4L2_CAP_SLICED_VBI_CAPTURE, "Sliced VBI Capture" },   // Is a sliced VBI capture device
   { V4L2_CAP_SLICED_VBI_OUTPUT,  "Sliced VBI Output" },    // Is a sliced VBI output device
   { V4L2_CAP_RDS_CAPTURE, "RDS Capture"  },                // RDS data capture
   { V4L2_CAP_VIDEO_OUTPUT_OVERLAY, "Output Overlay" },     // Can do video output overlay
   { V4L2_CAP_HW_FREQ_SEEK, "Freq Seek" },                  // Can do hardware frequency seek
   { V4L2_CAP_RDS_OUTPUT, "RDS Output" },                   // Is an RDS encoder

   /* Is a video capture device that supports multiplanar formats */
   { V4L2_CAP_VIDEO_CAPTURE_MPLANE, "Capture multiplane" },  
   /* Is a video output device that supports multiplanar formats */
   { V4L2_CAP_VIDEO_OUTPUT_MPLANE, "Output multiplane" },
   /* Is a video mem-to-mem device that supports multiplanar formats */
   { V4L2_CAP_VIDEO_M2M_MPLANE, "M2M multiplane" },
   /* Is a video mem-to-mem device */
   { V4L2_CAP_VIDEO_M2M, "M2M" },

   { V4L2_CAP_TUNER, "Tuner" },                             // has a tuner
   { V4L2_CAP_AUDIO, "Audio" },                             // has audio support
   { V4L2_CAP_RADIO, "Radio" },                             // is a radio device
   { V4L2_CAP_MODULATOR, "Modulator" },                     // has a modulator

   { V4L2_CAP_SDR_CAPTURE, "SDR Capture" },                 // Is a SDR capture device
   { V4L2_CAP_EXT_PIX_FORMAT, "Extended Pixelformat" },     // Supports the extended pixel format
   { V4L2_CAP_SDR_OUTPUT, "SDR Output" },                   // Is a SDR output device
   { V4L2_CAP_META_CAPTURE, "Metadata Capture" },           // Is a metadata capture device

   { V4L2_CAP_READWRITE, "read/write" },                    // read/write systemcalls
   { V4L2_CAP_ASYNCIO, "Async I/O" },                       // async I/O
   { V4L2_CAP_STREAMING, "Streaming" },                     // streaming I/O ioctls

#ifdef V4L2_CAP_META_OUTPUT
   { V4L2_CAP_META_OUTPUT, "metadata output" },             // Is a metadata output device
#endif
   
   { V4L2_CAP_TOUCH, "Touch" },                             // Is a touch device

   { V4L2_CAP_DEVICE_CAPS, "Device caps" },                 // sets device capabilities field
   { /* End */ },
   
  };

static char * buf_type_to_string(int buf_type)
  {
  switch(buf_type)
    {
    case V4L2_BUF_TYPE_VIDEO_OUTPUT:
      return "output";
      break;
    case V4L2_BUF_TYPE_VIDEO_CAPTURE:
      return "capture";
      break;
    case V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE:
      return "output (planar)";
      break;
    case V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE:
      return "capture (planar)";
      break;
    }
  return NULL;
  }

static void enum_formats(int fd, int type)
  {
  int idx = 0;
  struct v4l2_fmtdesc fmt;

  while(1)
    {
    fmt.index = idx++;
    fmt.type = type;

    if(my_ioctl(fd, VIDIOC_ENUM_FMT, &fmt) == -1)
      {
      return;
      }
    
    gavl_dprintf("  Format %d: %c%c%c%c %s\n", idx,
                 fmt.pixelformat & 0xff,
                 (fmt.pixelformat>>8) & 0xff,
                 (fmt.pixelformat>>16) & 0xff,
                 (fmt.pixelformat>>24) & 0xff,
                 fmt.description);
    }
  }

void gavl_v4l2_device_info(const char * dev)
  {
  char * flag_str = NULL;
  int idx;
  gavl_v4l2_device_t device;

  struct v4l2_capability cap;

  memset(&device, 0, sizeof(device));

  if((device.fd = open(dev, O_RDWR /* required */ | O_NONBLOCK, 0)) < 0)
    {
    return;
    }
  
  if(my_ioctl(device.fd, VIDIOC_QUERYCAP, &cap) == -1)
    {
    
    }

  query_controls(&device);

#ifdef DUMP_CONTROLS
  dump_controls(&device);
#endif
  
  gavl_dprintf("Device:       %s\n", dev);
  gavl_dprintf("Driver:       %s\n", cap.driver);
  gavl_dprintf("Card:         %s\n", cap.card);
  gavl_dprintf("Bus info:     %s\n", cap.bus_info);
  gavl_dprintf("Version:      %d\n", cap.version);
  
  idx = 0;
  while(capabilities[idx].cap_flag)
    {
    if(capabilities[idx].cap_flag & cap.capabilities)
      {
      if(flag_str)
        flag_str = gavl_strcat(flag_str, ", ");
      flag_str = gavl_strcat(flag_str, capabilities[idx].name);
      }
    idx++;
    }

  gavl_dprintf("Capabilities: %s\n", flag_str);

  if(flag_str)
    free(flag_str);

  if(cap.capabilities & (V4L2_CAP_VIDEO_OUTPUT | V4L2_CAP_VIDEO_M2M))
    {
    gavl_dprintf("Output formats\n");
    enum_formats(device.fd, V4L2_BUF_TYPE_VIDEO_OUTPUT);
    }
  
  if(cap.capabilities & (V4L2_CAP_VIDEO_OUTPUT_MPLANE | V4L2_CAP_VIDEO_M2M_MPLANE))
    {
    gavl_dprintf("Output formats (planar)\n");
    enum_formats(device.fd, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
    }

  if(cap.capabilities & (V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_VIDEO_M2M))
    {
    gavl_dprintf("Capture formats\n");
    enum_formats(device.fd, V4L2_BUF_TYPE_VIDEO_CAPTURE);
    }
  
  if(cap.capabilities & (V4L2_CAP_VIDEO_CAPTURE_MPLANE | V4L2_CAP_VIDEO_M2M_MPLANE))
    {
    gavl_dprintf("Capture formats (planar)\n");
    enum_formats(device.fd, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
    }

  gavl_dprintf("\n");

  //  dump_controls(&device);
  free_controls(&device);
  
  close(device.fd);
  }

void gavl_v4l2_device_infos()
  {
  int i;
  char * dev;

  for(i = 0; i < 128; i++)
    {
    dev = gavl_sprintf("/dev/video%d", i);
    gavl_v4l2_device_info(dev);
    free(dev);
    }
  }

/* Query formats, for which gavl_pixelformats exist */


static gavl_pixelformat_t * query_pixelformats(int fd, int buf_type)
  {
  int idx = 0;
  gavl_pixelformat_t pfmt;
  gavl_pixelformat_t * ret = NULL;
  int num_ret = 0;
  int ret_alloc = 0;
  struct v4l2_fmtdesc fmt;

  while(1)
    {
    memset(&fmt, 0, sizeof(fmt));
    
    fmt.index = idx++;
    fmt.type = buf_type;
  
    if(my_ioctl(fd, VIDIOC_ENUM_FMT, &fmt) == -1)
      break;

    if((pfmt = gavl_v4l2_pix_fmt_to_pixelformat(fmt.pixelformat, V4L2_QUANTIZATION_DEFAULT)) != GAVL_PIXELFORMAT_NONE)
      {
      if(!ret  || (num_ret == ret_alloc-1))
        {
        ret_alloc += 32;
        ret = realloc(ret, ret_alloc * sizeof(*ret));
        memset(ret + num_ret, 0, (ret_alloc-num_ret) * sizeof(*ret));
        }
      ret[num_ret] = pfmt;
      num_ret++;
      }
    }

  ret[num_ret] = GAVL_PIXELFORMAT_NONE;
  return ret;
  }

static void query_formats(int fd, int buf_type, gavl_array_t * ret)
  {
  int idx = 0;
  struct v4l2_fmtdesc fmt;
  struct v4l2_frmsizeenum fs;
  
  gavl_value_t val;
  gavl_dictionary_t * dict;
  
  while(1)
    {
    memset(&fmt, 0, sizeof(fmt));
    memset(&fs, 0, sizeof(fs));
    
    fmt.index = idx++;
    fmt.type = buf_type;
  
    if(my_ioctl(fd, VIDIOC_ENUM_FMT, &fmt) == -1)
      break;

    gavl_value_init(&val);
    dict = gavl_value_set_dictionary(&val);

    gavl_dictionary_set_int(dict, GAVL_V4L2_FORMAT_V4L_PIX_FMT, fmt.pixelformat);
    gavl_dictionary_set_int(dict, GAVL_V4L2_FORMAT_V4L_FLAGS, fmt.flags);

    gavl_dictionary_set_string(dict, GAVL_META_LABEL, (char*)fmt.description);

    if(fmt.flags & V4L2_FMT_FLAG_COMPRESSED)
      gavl_dictionary_set_int(dict, GAVL_V4L2_FORMAT_GAVL_CODEC_ID,
                              gavl_v4l2_pix_fmt_to_codec_id(fmt.pixelformat));
    else
      gavl_dictionary_set_int(dict, GAVL_V4L2_FORMAT_GAVL_PIXELFORMAT,
                              gavl_v4l2_pix_fmt_to_pixelformat(fmt.pixelformat, V4L2_QUANTIZATION_DEFAULT));

    fs.pixel_format = fmt.pixelformat;
    
    while(!my_ioctl(fd, VIDIOC_ENUM_FRAMESIZES, &fs))
      {
      switch(fs.type)
        {
        case V4L2_FRMSIZE_TYPE_DISCRETE:
          
          break;
        case V4L2_FRMSIZE_TYPE_CONTINUOUS:
          break;
        case V4L2_FRMSIZE_TYPE_STEPWISE:
          break;
        }
      fs.index++;
      }
    
    gavl_array_splice_val_nocopy(ret, -1, 0, &val);
    }
  
  }

#ifdef DUMP_CONTROLS

static struct
  {
  enum v4l2_ctrl_type type;
  const char * name;
  }
control_types[] =
  {
    { V4L2_CTRL_TYPE_INTEGER,      "INTEGER"      },
    { V4L2_CTRL_TYPE_BOOLEAN,      "BOOLEAN"      },
    { V4L2_CTRL_TYPE_MENU,         "MENU"         },
    { V4L2_CTRL_TYPE_BUTTON,       "BUTTON"       },
    { V4L2_CTRL_TYPE_INTEGER64,    "INTEGER64"    },
    { V4L2_CTRL_TYPE_CTRL_CLASS,   "CTRL_CLASS"   },
    { V4L2_CTRL_TYPE_STRING,       "STRING"       },
    { V4L2_CTRL_TYPE_BITMASK,      "BITMASK"      },
    { V4L2_CTRL_TYPE_INTEGER_MENU, "INTEGER_MENU" },
    { V4L2_CTRL_TYPE_U8,           "U8"           },
    { V4L2_CTRL_TYPE_U16,          "U16"          },
    { V4L2_CTRL_TYPE_U32,          "U32"          },
    { V4L2_CTRL_TYPE_AREA,         "AREA"         },
    { },
  };

static const char * control_type_name(enum v4l2_ctrl_type type)
  {
  int idx = 0;
  while(control_types[idx].type)
    {
    if(control_types[idx].type == type)
      return control_types[idx].name;
    idx++;
    }
  return "Unknown";
  }

static struct
  {
  int flag;
  const char * name;
  }
control_flag_names[] =
  {
    { V4L2_CTRL_FLAG_DISABLED,         "Disabled" },
    { V4L2_CTRL_FLAG_GRABBED,          "Grabbed" },
    { V4L2_CTRL_FLAG_READ_ONLY,        "ReadOnly" },
    { V4L2_CTRL_FLAG_UPDATE,           "Update" },
    { V4L2_CTRL_FLAG_INACTIVE,         "Inactive" },
    { V4L2_CTRL_FLAG_SLIDER,           "Slider" },
    { V4L2_CTRL_FLAG_WRITE_ONLY,       "WriteOnly" },
    { V4L2_CTRL_FLAG_VOLATILE,         "Volatile" },
    { V4L2_CTRL_FLAG_HAS_PAYLOAD,      "HasPayload" },
    { V4L2_CTRL_FLAG_EXECUTE_ON_WRITE, "ExecuteOnWrite" },
    { V4L2_CTRL_FLAG_MODIFY_LAYOUT,    "ModifyLayout" },
    { V4L2_CTRL_FLAG_DYNAMIC_ARRAY,    "DynamicArray" },
    { },
  };

static void print_flag_names(int flags)
  {
  int printed = 0;
  int idx = 0;
  
  while(control_flag_names[idx].flag)
    {
    if(control_flag_names[idx].flag & flags)
      {
      if(printed)
        gavl_dprintf(", ");

      gavl_dprintf("%s", control_flag_names[idx].name);
      
      printed = 1;
      }
    idx++;
    }
  }


static void dump_control(gavl_v4l2_control_t * ctrl)
  {
  int i;
  gavl_dprintf("Control %s Type: %s [%04x]\n", ctrl->ctrl.name,
               control_type_name(ctrl->ctrl.type),
               ctrl->ctrl.type);
    
  if((ctrl->ctrl.type != V4L2_CTRL_TYPE_BOOLEAN) &&
     (ctrl->ctrl.minimum != ctrl->ctrl.maximum))
    gavl_dprintf("  Range: %l"PRId64" - %l"PRId64"\n",
                 ctrl->ctrl.minimum,
                 ctrl->ctrl.maximum);

  if(ctrl->ctrl.flags)
    {
    gavl_dprintf("  Flags: ");
    print_flag_names(ctrl->ctrl.flags);
    gavl_dprintf("\n");
    }

  if(ctrl->menu_items)
    {
    gavl_dprintf("  Menu items:\n");

    for(i = 0; i < ctrl->num_menu_items; i++)
      gavl_dprintf("    %s\n", ctrl->menu_items[i].name);
    }
  }

static void dump_controls(gavl_v4l2_device_t * dev)
  {
  int i;
  for(i = 0; i < dev->num_controls; i++)
    dump_control(&dev->controls[i]);
  }
#endif

static void query_menu(int fd, gavl_v4l2_control_t * ctrl)
  {
  int i;
  int num = ctrl->ctrl.maximum - ctrl->ctrl.minimum + 1;
  ctrl->menu_items = calloc(num, sizeof(*ctrl->menu_items));
  
  for(i = 0; i < num; i++)
    {
    ctrl->menu_items[ctrl->num_menu_items].id    = ctrl->ctrl.id;
    ctrl->menu_items[ctrl->num_menu_items].index = ctrl->ctrl.minimum + i;
    
    if(my_ioctl(fd, VIDIOC_QUERYMENU, &ctrl->menu_items[ctrl->num_menu_items]) == 0)
      ctrl->num_menu_items++;
    }
  }
 
static void query_controls(gavl_v4l2_device_t * dev)
  {
  int idx = 0;
  struct v4l2_query_ext_ctrl query_ext_ctrl;

  memset(&query_ext_ctrl, 0, sizeof(query_ext_ctrl));

  query_ext_ctrl.id = V4L2_CTRL_FLAG_NEXT_CTRL | V4L2_CTRL_FLAG_NEXT_COMPOUND;
  while(my_ioctl(dev->fd, VIDIOC_QUERY_EXT_CTRL, &query_ext_ctrl) == 0)
    {
    if(!(query_ext_ctrl.flags & V4L2_CTRL_FLAG_DISABLED))
      dev->num_controls++;
    
    query_ext_ctrl.id |= V4L2_CTRL_FLAG_NEXT_CTRL | V4L2_CTRL_FLAG_NEXT_COMPOUND;
    }

  if(!dev->num_controls)
    return;
  
  if(errno != EINVAL)
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "VIDIOC_QUERY_EXT_CTRL failed");
    return;
    }
  
  memset(&query_ext_ctrl, 0, sizeof(query_ext_ctrl));

  dev->controls = calloc(dev->num_controls, sizeof(*dev->controls));
  
  dev->controls[0].ctrl.id = V4L2_CTRL_FLAG_NEXT_CTRL | V4L2_CTRL_FLAG_NEXT_COMPOUND;
  while(0 == ioctl(dev->fd, VIDIOC_QUERY_EXT_CTRL, &dev->controls[idx].ctrl))
    {
    if(query_ext_ctrl.flags & V4L2_CTRL_FLAG_DISABLED)
      {
      dev->controls[idx].ctrl.id |= V4L2_CTRL_FLAG_NEXT_CTRL | V4L2_CTRL_FLAG_NEXT_COMPOUND;
      continue;
      }

    if(dev->controls[idx].ctrl.type == V4L2_CTRL_TYPE_MENU)
      query_menu(dev->fd, &dev->controls[idx]);
    
    idx++;

    if(idx < dev->num_controls)
      {
      dev->controls[idx].ctrl.id = dev->controls[idx-1].ctrl.id;
      dev->controls[idx].ctrl.id |= (V4L2_CTRL_FLAG_NEXT_CTRL | V4L2_CTRL_FLAG_NEXT_COMPOUND);
      }
    else
      break;
    }
  //  dump_controls(dev);
  }

static void free_controls(gavl_v4l2_device_t * dev)
  {
  int i;
  if(!dev->controls)
    return;
  for(i = 0; i < dev->num_controls; i++)
    {
    if(dev->controls[i].menu_items)
      free(dev->controls[i].menu_items);
    }
  free(dev->controls);
  }

#if 0
static void query_framesizes(int fd, int buf_type, gavl_array_t * ret)
  {
  
  }
#endif

static const struct
  {
  gavl_v4l2_device_type_t type;
  const char * name;
  }
device_types[] =
  {
    { GAVL_V4L2_DEVICE_SOURCE,  "Source"  },
    { GAVL_V4L2_DEVICE_SINK,    "Sink"    },
    { GAVL_V4L2_DEVICE_ENCODER, "Encoder" },
    { GAVL_V4L2_DEVICE_DECODER, "Decoder" },
    { GAVL_V4L2_DEVICE_CONVERTER, "Converter" },
    { GAVL_V4L2_DEVICE_UNKNOWN, "Unknown" },
    { GAVL_V4L2_DEVICE_LOOPBACK, "Loopback" },
    { },
  };

static const char * get_type_label(gavl_v4l2_device_type_t type)
  {
  int idx = 0;
  
  while(device_types[idx].name)
    {
    if(type == device_types[idx].type)
      return device_types[idx].name;
    idx++;
    }
  return NULL;
  }

static int formats_compressed(const gavl_array_t * arr)
  {
  const gavl_dictionary_t * fmt;
  int flags;
  
  /* Just checking the first format should be sufficient */

  if(arr->num_entries < 1)
    return 0;
  
  if((fmt = gavl_value_get_dictionary(&arr->entries[0])) &&
     gavl_dictionary_get_int(fmt, GAVL_V4L2_FORMAT_V4L_FLAGS, &flags) &&
     (flags & V4L2_FMT_FLAG_COMPRESSED))
    return 1;
  else
    return 0;
  }


#define IS_PLANAR(buf_type) \
  ((buf_type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE) || (buf_type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE))

#define IS_CAPTURE(buf_type)                                             \
  ((buf_type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) || (buf_type == V4L2_BUF_TYPE_VIDEO_CAPTURE))

#define IS_OUTPUT(buf_type)                                            \
  ((buf_type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE) || (buf_type == V4L2_BUF_TYPE_VIDEO_OUTPUT))

static int dequeue_buffer(port_t * p, int memory,
                          int * flags, gavl_time_t * timestamp)
  {
  int i;
  struct v4l2_buffer buf;
  struct v4l2_plane planes[GAVL_MAX_PLANES];

  /* Look for buffer, which were never queued before */
  if(IS_OUTPUT(p->buf_type))
    {
    for(i = 0; i < p->num_bufs; i++)
      {
      if(!(p->bufs[i].flags & GAVL_V4L2_BUFFER_FLAG_QUEUED))
        return i;
      }
    }
  
  //  fprintf(stderr, "dequeue_buffer: %d %d\n", type, dev->capture.buf_type);
  
  /* Dequeue buffer */
  memset(&buf, 0, sizeof(buf));

  if(IS_PLANAR(p->buf_type))
    {
    memset(planes, 0, GAVL_MAX_PLANES*sizeof(planes[0]));
    buf.m.planes = planes;
    buf.length = GAVL_MAX_PLANES;
    }
  
  buf.type = p->buf_type;
  buf.memory = memory;
  
  if(my_ioctl(p->dev->fd, VIDIOC_DQBUF, &buf) == -1)
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "VIDIOC_DQBUF failed: %s", strerror(errno));
    return -1;
    }
#ifdef DUMP_QUEUE
    gavl_dprintf("Dequeued buf %d\n", buf.index);
#endif
    
  if(IS_CAPTURE(p->buf_type))
    {
    if(IS_PLANAR(p->buf_type))
      p->bufs[buf.index].bytesused = buf.m.planes[0].bytesused;
    else
      p->bufs[buf.index].bytesused = buf.bytesused;

    if(buf.flags & V4L2_BUF_FLAG_LAST)
      p->dev->flags |= GOT_LAST;
    
    p->cur_idx = buf.index;
    }
  
  if(flags)
    *flags = buf.flags;

  if(timestamp)
    {
    *timestamp = buf.timestamp.tv_sec;
    *timestamp *= GAVL_TIME_SCALE;
    *timestamp += buf.timestamp.tv_usec;
    }

  
  
  //  p->bufs[buf.index].flags &= ~GAVL_V4L2_BUFFER_FLAG_QUEUED;
  
  return buf.index;
  }

static gavl_v4l2_buffer_t * get_buffer_output(gavl_v4l2_device_t * dev)
  {
  int idx;
  
  idx = dequeue_buffer(&dev->output, V4L2_MEMORY_MMAP, NULL, NULL);
  
  dev->output.cur_idx = idx;
  dev->output.bufs[idx].flags &= ~GAVL_V4L2_BUFFER_FLAG_QUEUED;
  return &dev->output.bufs[idx];
  }

static int done_buffer_capture(gavl_v4l2_device_t * dev)
  {
  if(dev->capture.cur_idx < 0)
    return 1;

  if(my_ioctl(dev->fd, VIDIOC_QBUF, &dev->capture.bufs[dev->capture.cur_idx].buf) == -1)
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "VIDIOC_QBUF failed for capture (index: %d): %s",
             dev->capture.cur_idx, strerror(errno));
    return 0;
    }
#ifdef DUMP_QUEUE
  gavl_dprintf("Queued buf %d\n", dev->capture.cur_idx);
#endif
  dev->capture.bufs[dev->capture.cur_idx].flags |= GAVL_V4L2_BUFFER_FLAG_QUEUED;
  dev->capture.cur_idx = -1;
  return 1;
  }

static int done_buffer_capture_pool(gavl_v4l2_device_t * dev)
  {
  int i;

  /* Unref frame from before */
  if(dev->capture.cur_idx >= 0)
    {
    gavl_hw_video_frame_unref(dev->capture.ctx->frames[dev->capture.cur_idx].frame);
    dev->capture.cur_idx = -1;
    }
  
  for(i = 0; i < dev->capture.num_bufs; i++)
    {
    if(!(dev->capture.bufs[i].flags & GAVL_V4L2_BUFFER_FLAG_QUEUED) &&
       !gavl_hw_video_frame_refcount(dev->capture.ctx->frames[i].frame))
      {
      //      fprintf(stderr, "done_buffer_capture_pool: %d\n", i);
      
      if(my_ioctl(dev->fd, VIDIOC_QBUF, &dev->capture.bufs[i].buf) == -1)
        {
        gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "VIDIOC_QBUF failed for capture (index: %d): %s",
                 i, strerror(errno));
        //        return 0;
        //        continue;
        }
#ifdef DUMP_QUEUE
      gavl_dprintf("Queued buf %d\n", i);
#endif
      dev->capture.bufs[i].flags |= GAVL_V4L2_BUFFER_FLAG_QUEUED;
      }
    
    }
  
  return 1;
  }

static int ensure_capture_frame(gavl_v4l2_device_t * dev)
  {
  int result;
  struct timespec ts;
  int timeout_ms = 1000; // 1 sec.

  done_buffer_capture_pool(dev);
  
  /* We need to decrement the semaphore */
  while(1)
    {
    result = sem_trywait(&dev->capture.ctx->reftab->free_buffers);
    
    if(!result)
      return 1;

    if(errno == EINTR)
      continue;
    else
      break;
    }
    
  /* Wait for a free buffer */
    
    
  // Get current time (CLOCK_REALTIME required!)
  clock_gettime(CLOCK_REALTIME, &ts);
  
  // Add timeout
  ts.tv_sec += timeout_ms / 1000;
  ts.tv_nsec += (timeout_ms % 1000) * 1000000;
    
  // Normalize (if nsec >= 1 second)
  if(ts.tv_nsec >= 1000000000)
    {
    ts.tv_sec++;
    ts.tv_nsec -= 1000000000;
    }
    
  // Wait with timeout
  while(sem_timedwait(&dev->capture.ctx->reftab->free_buffers, &ts) == -1)
    {
    if(errno != EINTR)
      {
      gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "Got no free frame");
      return 0;
      }
    }
  
  /* Queue free buffers */
  done_buffer_capture_pool(dev);
  return 1;
  
  }

static gavl_packet_t * gavl_v4l2_device_get_packet_write(gavl_v4l2_device_t * dev)
  {
  
  if(!get_buffer_output(dev))
    return NULL;
  
  dev->output.packet.buf.buf   = dev->output.bufs[dev->output.cur_idx].ptrs[0];
  
  if(IS_PLANAR(dev->output.buf_type))
    dev->output.packet.buf.alloc = dev->output.bufs[dev->output.cur_idx].planes[0].length;
  else
    dev->output.packet.buf.alloc = dev->output.bufs[dev->output.cur_idx].buf.length;
  
  dev->output.packet.buf.len   = 0;
  
  return &dev->output.packet;
  
  }

static void set_buf_pts(struct v4l2_buffer * buf, gavl_time_t pts)
  {
  if(pts < 0)
    {
    buf->timestamp.tv_sec = pts / 1000000 - 1;
    }
  else
    {
    buf->timestamp.tv_sec = pts / 1000000;
    }
  
  buf->timestamp.tv_usec = pts - buf->timestamp.tv_sec * 1000000;
  buf->flags |= V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC | V4L2_BUF_FLAG_TIMESTAMP_COPY | V4L2_BUF_FLAG_TSTAMP_SRC_SOE;
  
  }

static gavl_sink_status_t gavl_v4l2_device_put_packet_write(gavl_v4l2_device_t * dev)
  {
  gavl_v4l2_buffer_t * current_buf = &dev->output.bufs[dev->output.cur_idx];
  /* Queue compressed frame */
  
#ifdef DUMP_PACKETS
  fprintf(stderr, "Sending packet\n");
  gavl_packet_dump(&dev->packet);
#endif
  
  current_buf->buf.flags = 0;
  
  //  fprintf(stderr, "Packet pts: %"PRId64"\n", dev->packet.pts);
  
  if(IS_PLANAR(dev->output.buf_type))
    current_buf->buf.m.planes[0].bytesused = dev->output.packet.buf.len;
  else
    current_buf->buf.bytesused = dev->output.packet.buf.len;
  
  if(dev->output.packet.flags & GAVL_PACKET_KEYFRAME)
    current_buf->buf.flags |= V4L2_BUF_FLAG_KEYFRAME;
  
  set_buf_pts(&current_buf->buf, dev->output.packet.pts);
  
  current_buf->buf.field = V4L2_FIELD_NONE;

  if(my_ioctl(dev->fd, VIDIOC_QBUF, &current_buf->buf) == -1)
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "VIDIOC_QBUF failed for output: %s", strerror(errno));
    return GAVL_SINK_ERROR;
    }
#ifdef DUMP_QUEUE
    gavl_dprintf("Queued buf %d\n", current_buf->buf.index);
#endif

  current_buf->flags |= GAVL_V4L2_BUFFER_FLAG_QUEUED;
  dev->output.cur_idx = -1;

  return GAVL_SINK_OK;
  }

static int send_decoder_packet(gavl_v4l2_device_t * dev)
  {
  gavl_source_status_t st;
  gavl_packet_t * p = gavl_v4l2_device_get_packet_write(dev);

  /* Send EOF */
  
  if(((st = gavl_packet_source_read_packet(dev->psrc_src, &p)) != GAVL_SOURCE_OK))
    {
    // EOF is no error
    // gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "send_decoder_packet failed, got no packet (source status %d)", st);
    
    if(!(dev->flags & DECODER_SENT_EOS))
      {
      /* Send EOS */
    
      struct v4l2_decoder_cmd cmd;
      memset(&cmd, 0, sizeof(cmd));
    
      cmd.cmd = V4L2_DEC_CMD_STOP;

      if(my_ioctl(dev->fd, VIDIOC_DECODER_CMD, &cmd) == -1)
        {
        gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "V4L2_DEC_CMD_STOP failed %s", strerror(errno));
        }
      dev->flags |= DECODER_SENT_EOS;
      //      fprintf(stderr, "Sent EOS\n");
      return 1;
      }
    else
      {
      return 0;
      }
    }
  
  if(gavl_v4l2_device_put_packet_write(dev) != GAVL_SINK_OK)
    return 0;
  
  dev->decoder_delay++;
  gavl_packet_pts_cache_push_packet(dev->cache, p);
  dev->output.frame_counter++;
  //  fprintf(stderr, "Sent Packet %"PRId64"\n", p->pts);
  return 1;
  }

static int request_buffers_mmap(port_t * port, int count)
  {
  int i, j;
  
  struct v4l2_requestbuffers req;

  memset(&req, 0, sizeof(req));

  if(port->bufs)
    free(port->bufs); // Paranoia

  port->bufs = calloc(count, sizeof(*port->bufs));
  
  req.count = count;
  req.type = port->buf_type;
  req.memory = V4L2_MEMORY_MMAP;

  if(my_ioctl(port->dev->fd, VIDIOC_REQBUFS, &req) == -1)
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "Requesting buffers failed: %s", strerror(errno));
    return 0;
    }

  gavl_log(GAVL_LOG_INFO, LOG_DOMAIN, "Requested %d buffers for %s, got %d", count,
           buf_type_to_string(port->buf_type), req.count);

  for(i = 0; i < req.count; i++)
    {
    port->bufs[i].buf.index = i;
    port->bufs[i].buf.type = port->buf_type;
    
    if(IS_PLANAR(port->buf_type))
      {
      port->bufs[i].buf.m.planes = port->bufs[i].planes;
      port->bufs[i].buf.length = GAVL_MAX_PLANES;
      }
    
    if(my_ioctl(port->dev->fd, VIDIOC_QUERYBUF, &port->bufs[i].buf) == -1)
      {
      gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "VIDIOC_QUERYBUF failed: %s", strerror(errno));
      return 0;
      }

#if 0    
    if(buf.flags & V4L2_BUF_FLAG_TIMESTAMP_COPY)
      {
      fprintf(stderr, "Copy timestamps\n");
      }
#endif
    
    port->bufs[i].total = req.count;
    
    if(IS_PLANAR(port->buf_type))
      {
      if(port->bufs[i].buf.length > GAVL_MAX_PLANES)
        {
        gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "%d planes not supported", port->bufs[i].buf.length);
        return 0;
        }
      
      for(j = 0; j < port->bufs[i].buf.length; j++)
        {
        port->bufs[i].ptrs[j] = mmap(NULL, port->bufs[i].buf.m.planes[j].length,
                                     PROT_READ | PROT_WRITE, MAP_SHARED,
                                     port->dev->fd,
                                     port->bufs[i].buf.m.planes[j].m.mem_offset);
        }

      }
    else
      {
      port->bufs[i].ptrs[0] = mmap(NULL, port->bufs[i].buf.length,
                                   PROT_READ | PROT_WRITE, MAP_SHARED,
                                   port->dev->fd, port->bufs[i].buf.m.offset);
      }
    
    }
  return req.count;
  }


static void release_buffers_mmap(gavl_v4l2_device_t * dev, int type, int count)
  {
  int i, j;
  struct v4l2_requestbuffers req;
  port_t * port = (IS_OUTPUT(type) ? &dev->output : &dev->capture);
  
  memset(&req, 0, sizeof(req));

  for(i = 0; i < port->bufs[0].total; i++)
    {
    if(IS_PLANAR(type))
      {
      for(j = 0; j < port->bufs[i].buf.length; j++)
        munmap(port->bufs[i].ptrs[j], port->bufs[i].buf.m.planes[j].length);
      }
    else
      munmap(port->bufs[i].ptrs[0], port->bufs[i].buf.length);
    }
  
  req.count = 0;
  req.type = type;
  req.memory = V4L2_MEMORY_MMAP;

  if(my_ioctl(dev->fd, VIDIOC_REQBUFS, &req) == -1)
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "VIDIOC_REQBUFS for releasing failed: %s", strerror(errno));
    }
  memset(port->bufs, 0, count * sizeof(port->bufs[0]));
  }

#if 0

static int request_buffers_dmabuf(port_t * port, int count)
  {
  int i;
  struct v4l2_requestbuffers req;
  memset(&req, 0, sizeof(req));
  
  req.count = count;
  req.type = port->buf_type;
  req.memory = V4L2_MEMORY_DMABUF;

  if(my_ioctl(port->dev->fd, VIDIOC_REQBUFS, &req) == -1)
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "Requesting buffers failed: %s", strerror(errno));
    return 0;
    }
  gavl_log(GAVL_LOG_INFO, LOG_DOMAIN, "Requested %d buffers, got %d", count, req.count);

  for(i = 0; i < req.count; i++)
    {
    
    }

  return 1;
  }

static void release_buffers_dmabuf(port_t * port, int count)
  {
  struct v4l2_requestbuffers req;
  memset(&req, 0, sizeof(req));
  req.count = 0;
  req.type = port->buf_type;
  req.memory = V4L2_MEMORY_DMABUF;

  if(my_ioctl(port->dev->fd, VIDIOC_REQBUFS, &req) == -1)
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "VIDIOC_REQBUFS for releasing failed: %s", strerror(errno));
    } 
  memset(port->bufs, 0, count * sizeof(*port->bufs));
  }
#endif

gavl_v4l2_device_t * gavl_v4l2_device_open(const gavl_dictionary_t * dev,
                                           const gavl_dictionary_t * url_vars)
  {
  gavl_v4l2_device_t * ret = calloc(1, sizeof(*ret));
  
  const char * path;

  ret->capture.dev = ret;
  ret->output.dev = ret;

  /* Set buf_idx to -1 because buffer indices should never be copied accidentally
     from output to the capture port */
  gavl_packet_init(&ret->output.packet);
  gavl_packet_init(&ret->capture.packet);
  
  gavl_dictionary_copy(&ret->dev, dev);
  
  if(!(path = gavl_dictionary_get_string(dev, GAVL_META_URI)))
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "BUG: Path member missing");
    goto fail;
    }
  
  gavl_log(GAVL_LOG_INFO, LOG_DOMAIN, "Opening %s", path);
  
  if((ret->fd = open(path, O_RDWR /* required */ | O_NONBLOCK, 0)) < 0)
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "Couldn't open %s: %s", path, strerror(errno));
    goto fail;
    }
  query_controls(ret);
#ifdef DUMP_CONTROLS
  dump_controls(ret);
#endif
  ret->output.ctx =
    gavl_hw_context_create_internal(&ret->output, &output_funcs,
                                    GAVL_HW_V4L2_BUFFER, GAVL_HW_SUPPORTS_VIDEO);
  
  ret->capture.ctx =
    gavl_hw_context_create_internal(&ret->capture, &capture_funcs,
                                    GAVL_HW_V4L2_BUFFER, GAVL_HW_SUPPORTS_VIDEO);

  ret->capture.ctx->flags |= (HW_CTX_FLAG_CREATOR | HW_CTX_FLAG_VIDEO);
  ret->capture.ctx->mode = GAVL_HW_FRAME_MODE_MAP;

  if(url_vars)
    {
    gavl_dictionary_copy(&ret->url_vars, url_vars);
    fprintf(stderr, "Got url variables\n");
    gavl_dictionary_dump(&ret->url_vars, 2);
    }
  return ret;

  fail:

  if(ret)
    gavl_v4l2_device_close(ret);
  
  return NULL;
  }

#if 0
static void dump_fmt(gavl_v4l2_device_t * dev, const struct v4l2_format * fmt)
  {
  int i;
  fprintf(stderr, "Format\n");
  if(dev->planar)
    {
    fprintf(stderr, "  Size:        %dx%d\n", fmt->fmt.pix_mp.width, 
            fmt->fmt.pix_mp.height);
    
    fprintf(stderr, "  Pixelformat: %c%c%c%c\n",
            (fmt->fmt.pix_mp.pixelformat) & 0xff,
            (fmt->fmt.pix_mp.pixelformat >> 8) & 0xff,
            (fmt->fmt.pix_mp.pixelformat >> 16) & 0xff,
            (fmt->fmt.pix_mp.pixelformat >> 24) & 0xff);
    
    fprintf(stderr, "  Planes:      %d\n", fmt->fmt.pix_mp.num_planes);

    for(i = 0; i < fmt->fmt.pix_mp.num_planes; i++)
      {
      fprintf(stderr, "  Plane %d:\n", i);
      fprintf(stderr, "    Sizeimage:    %d\n", fmt->fmt.pix_mp.plane_fmt[i].sizeimage);
      fprintf(stderr, "    Bytesperline: %d\n", fmt->fmt.pix_mp.plane_fmt[i].bytesperline);
      }

    
    
    }
  }
#endif


static int stream_on(gavl_v4l2_device_t * dev, int type)
  {
  if(my_ioctl(dev->fd, VIDIOC_STREAMON, &type) == -1)
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "VIDIOC_STREAMON failed for %s: %s", buf_type_to_string(type), strerror(errno));
    return 0;
    }
  
  if(IS_CAPTURE(type))
    {
    dev->flags |= CAPTURE_STREAM_ON;
    dev->capture.cur_idx = -1;
    }
  else if(IS_OUTPUT(type))
    {
    dev->flags |= OUTPUT_STREAM_ON;
    dev->output.cur_idx = -1;
    }
  
  return 1;
  }

static int stream_off(gavl_v4l2_device_t * dev, int type)
  {
  if(my_ioctl(dev->fd, VIDIOC_STREAMOFF, &type) == -1)
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "VIDIOC_STREAMOFF failed: %s", strerror(errno));
    return 0;
    }

  if(IS_CAPTURE(type))
    dev->flags &= ~CAPTURE_STREAM_ON;
  else if(IS_OUTPUT(type))
    dev->flags &= ~OUTPUT_STREAM_ON;
  
  return 1;
  }

static int queue_frame_capture(gavl_v4l2_device_t * dev, int idx)
  {
  struct v4l2_buffer buf;
  struct v4l2_plane planes[GAVL_MAX_PLANES];

  //  fprintf(stderr, "queue_frame_capture: %d\n", idx);
  
  memset(&buf, 0, sizeof(buf));

  if(IS_PLANAR(dev->capture.buf_type))
    {
    memset(planes, 0, GAVL_MAX_PLANES*sizeof(planes[0]));
    buf.m.planes = planes;
    buf.length = GAVL_MAX_PLANES;
    }
  
  buf.type = dev->capture.buf_type;
  
  buf.index = idx;
  buf.memory = V4L2_MEMORY_MMAP;
  
  if(my_ioctl(dev->fd, VIDIOC_QBUF, &buf) == -1)
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "VIDIOC_QBUF failed: %s", strerror(errno));
    return 0;
    }
#ifdef DUMP_QUEUE
    gavl_dprintf("Queued buf %d\n", buf.index);
#endif
  
  dev->capture.bufs[idx].flags |= GAVL_V4L2_BUFFER_FLAG_QUEUED;
  
  return 1;
  
  }

static void init_frame_pool(port_t * p)
  {
  int i;
  const gavl_dictionary_t * dict;
  
  gavl_hw_ctx_set_max_frames(p->ctx, p->num_bufs);

  /* Check for shared pool */
  if(p->dev->buffer_formats.num_entries &&
     (dict = can_export_v4l2(p->ctx, &p->dev->buffer_formats)) &&
     gavl_hw_buf_desc_is_shared(dict))
    {
    gavl_log(GAVL_LOG_INFO, LOG_DOMAIN, "Intitializing shared frame pool");
    gavl_hw_ctx_set_shared(p->ctx);
    }
  
  for(i = 0; i < p->num_bufs; i++)
    {
    gavl_video_frame_t * frame = gavl_video_frame_create(NULL);
    frame->buf_idx = i;
    frame->hwctx = p->ctx;
    frame->storage = p;

    buffer_to_video_frame_mmap_internal(p, &p->bufs[i], frame);
    gavl_hw_frame_pool_add(p->ctx, frame, i);
    }
  }

static void handle_decoder_event(gavl_v4l2_device_t * dev)
  {
  struct v4l2_event ev;
  
  while(!my_ioctl(dev->fd, VIDIOC_DQEVENT, &ev))
    {
    //    fprintf(stderr, "Got event %d\n", ev.type);
    
    switch(ev.type)
      {
      case V4L2_EVENT_SOURCE_CHANGE:
        //        fprintf(stderr, "Source changed\n");

        if(ev.u.src_change.changes & V4L2_EVENT_SRC_CH_RESOLUTION)
          {
          int i;
          memset(&dev->capture.fmt, 0, sizeof(dev->capture.fmt));
          
          //          fprintf(stderr, "Resolution changed\n");
          
          dev->capture.fmt.type = dev->capture.buf_type;
          
          if(my_ioctl(dev->fd, VIDIOC_G_FMT, &dev->capture.fmt) == -1)
            {
            gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "VIDIOC_G_FMT failed: %s", strerror(errno));
            }
          //          dump_fmt(dev, &dev->capture.fmt);
          
          dev->capture.num_bufs = request_buffers_mmap(&dev->capture,
                                                       DECODER_NUM_FRAMES);

          for(i = 0; i < dev->capture.num_bufs; i++)
            {
            queue_frame_capture(dev, i);
            }
          stream_on(dev, dev->capture.buf_type);
          
          //      fprintf(stderr, "Re-created buffers\n");

          dev->flags |= DECODER_HAVE_FORMAT;
          }

        break;
      case V4L2_EVENT_EOS:
        dev->flags |= DECODER_GOT_EOS;
        //        fprintf(stderr, "V4L2: Got EOS\n");
        break;
      }
    }
  }

static int do_poll(gavl_v4l2_device_t * dev, int events, int * revents)
  {
  int result;
  struct pollfd fds;

  //  fprintf(stderr, "do_poll\n");
  
  fds.fd = dev->fd;
  
  
  fds.events = events;

  if(fds.events & POLLIN)
    fds.events |= POLLRDNORM;

  if(fds.events & POLLOUT)
    fds.events |= POLLWRNORM;
  
  fds.revents = 0;
  
  result = poll(&fds, 1, POLL_TIMEOUT);

  if(result == -1)
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "poll() failed: %s", strerror(errno));
    return 0;
    }
  else if(!result)
    gavl_log(GAVL_LOG_WARNING, LOG_DOMAIN, "poll timeout");
  //  else
  //    fprintf(stderr, "Poll returned: %d\n", result);
  
  *revents = 0;
  
  if(fds.revents & (POLLIN|POLLRDNORM))
    *revents |= POLLIN;

  if(fds.revents & (POLLOUT|POLLWRNORM))
    *revents |= POLLOUT;

  if(fds.revents & POLLPRI)
    *revents |= POLLPRI;
  
  return 1;
  }

static void buffer_to_video_frame_mmap_internal(port_t * port,
                                                gavl_v4l2_buffer_t * buf,
                                                gavl_video_frame_t * f)
  {
  const struct v4l2_format * v4l2_fmt = &port->fmt;
  gavl_video_format_t * gavl_fmt = &port->format;
  int gavl_planes = gavl_pixelformat_num_planes(gavl_fmt->pixelformat);

  switch(gavl_planes)
    {
    case 1:
      if(IS_PLANAR(port->buf_type))
        f->strides[0] = v4l2_fmt->fmt.pix_mp.plane_fmt[0].bytesperline;
      else
        f->strides[0] = v4l2_fmt->fmt.pix.bytesperline;;
      f->planes[0] = buf->ptrs[0];
      break;
    case 3:
      if(IS_PLANAR(port->buf_type) && (v4l2_fmt->fmt.pix_mp.num_planes == 3))
        {
        f->strides[0] = v4l2_fmt->fmt.pix_mp.plane_fmt[0].bytesperline;
        f->planes[0] = buf->ptrs[0];

        /* Swap U and V */
        if(v4l2_fmt->fmt.pix_mp.pixelformat == V4L2_PIX_FMT_YVU420)
          {
          f->strides[1] = v4l2_fmt->fmt.pix_mp.plane_fmt[2].bytesperline;
          f->planes[1] = buf->ptrs[2];
          f->strides[2] = v4l2_fmt->fmt.pix_mp.plane_fmt[1].bytesperline;
          f->planes[2] = buf->ptrs[1];
          }
        else
          {
          f->strides[1] = v4l2_fmt->fmt.pix_mp.plane_fmt[1].bytesperline;
          f->planes[1]  = buf->ptrs[1];
          f->strides[2] = v4l2_fmt->fmt.pix_mp.plane_fmt[2].bytesperline;
          f->planes[2]  = buf->ptrs[2];
          }
        }
      else
        {
        int sizeimage;
        int sub_h = 0;
        int sub_v = 0;
        gavl_pixelformat_chroma_sub(gavl_fmt->pixelformat, &sub_h, &sub_v);

        if(IS_PLANAR(port->buf_type))
          {
          f->strides[0] = v4l2_fmt->fmt.pix_mp.plane_fmt[0].bytesperline;
          sizeimage = v4l2_fmt->fmt.pix_mp.plane_fmt[0].sizeimage;
          }
        else
          {
          f->strides[0] = v4l2_fmt->fmt.pix.bytesperline;
          sizeimage = v4l2_fmt->fmt.pix.sizeimage;
          }

        sizeimage *= (sub_h * sub_v);
        sizeimage /= (2 + sub_h * sub_v);
        
        f->planes[0] = buf->ptrs[0];

        f->strides[1] = f->strides[0] / sub_h;
        f->strides[2] = f->strides[1];
        
        /* Swap U and V */
        if(v4l2_fmt->fmt.pix_mp.pixelformat == V4L2_PIX_FMT_YVU420)
          {
          f->planes[2] = f->planes[0] + sizeimage;
          f->planes[1] = f->planes[2] + sizeimage / (sub_h * sub_v);
          }
        else
          {
          f->planes[1] = f->planes[0] + sizeimage;
          f->planes[2] = f->planes[1] + sizeimage / (sub_h * sub_v);
          }
        }
      break;
    }
#if 0
  fprintf(stderr, "buffer_to_video_frame_mmap_internal %p %p %p %d %d %d\n",
          f->planes[0], f->planes[1], f->planes[2], 
          f->strides[0], f->strides[1], f->strides[2]);
#endif
  }

#if 0
static void buffer_to_video_frame_mmap(port_t * port)
  {
  gavl_video_frame_t * f = port->vframe;
  buffer_to_video_frame_mmap_internal(port,
                                      port->current_buf,
                                      f);
  
  f->hwctx = port->ctx;
  f->storage = port->current_buf;
  f->buf_idx = port->current_buf->buf.index;
  //  fprintf(stderr, "frame->buf_idx: %d\n", f->buf_idx);
  }
#endif

static gavl_source_status_t get_frame_decoder(void * priv, gavl_video_frame_t ** frame)
  {
  int pollev = 0;
  gavl_v4l2_device_t * dev = priv;

  int events_requested;
  
  /* Send frame back to the queue */
  //  done_buffer_capture_pool(dev);

  if(!ensure_capture_frame(dev))
    return GAVL_SOURCE_EOF;
  
  //  fprintf(stderr, "get_frame_decoder...");
  
  if(dev->flags & GOT_LAST)
    return GAVL_SOURCE_EOF;
  
  while(1)
    {
    if(dev->flags & GOT_LAST)
      return GAVL_SOURCE_EOF;
    
    events_requested = POLLIN | POLLPRI;
    
    if(!(dev->flags & DECODER_SENT_EOS) && (dev->decoder_delay < DECODER_NUM_PACKETS))
      events_requested |= POLLOUT;
    
    do_poll(dev, events_requested, &pollev);

#if 0
    fprintf(stderr, "Do poll decode: %d %d %d %d\n",
            !!(pollev & POLLIN), !!(pollev & POLLOUT), !!(pollev & POLLPRI),
            dev->decoder_delay);
#endif
    
    if(pollev & POLLPRI)
      {
      handle_decoder_event(dev);
      }
    
    if(pollev & POLLOUT)
      {
      if(!send_decoder_packet(dev))
        return GAVL_SOURCE_EOF;
      }
    
    if(pollev & POLLIN)
      {
      int idx;
      gavl_video_frame_t * f;
      int flags = 0;
      
      idx = dequeue_buffer(&dev->capture, V4L2_MEMORY_MMAP, &flags, NULL);
      
      if((idx < 0) || !(dev->capture.bufs[idx].bytesused))
        {
        //        fprintf(stderr, "Got EOF 1\n");
        return GAVL_SOURCE_EOF;
        }
      /* Set output buffer to frame */

      f = dev->capture.ctx->frames[idx].frame;

      dev->capture.bufs[idx].flags &= ~GAVL_V4L2_BUFFER_FLAG_QUEUED;
      
      gavl_hw_video_frame_ref(f);
      
      if(!gavl_packet_pts_cache_get_first(dev->cache, f))
        {
        //        fprintf(stderr, "Got EOF 2\n");
        return GAVL_SOURCE_EOF;
        }
      
      //      fprintf(stderr, "Frame pts: %"PRId64"\n", f->timestamp);
      
      if(frame)
        *frame = f;
      
      dev->decoder_delay--;

      //      fprintf(stderr, "get_frame_decoder...done\n");
      dev->capture.frame_counter++;
      return GAVL_SOURCE_OK;
      }
    
    }
  //  fprintf(stderr, "get_frame_decoder...EOF\n");
  return GAVL_SOURCE_EOF;
  }

#if 1
void gavl_v4l2_device_resync_decoder(gavl_v4l2_device_t * dev)
  {
  int i;
  int pollev = 0;
  
  //  fprintf(stderr, "Resync...\n");
  
  stream_off(dev, dev->capture.buf_type);
  stream_off(dev, dev->output.buf_type);

  gavl_packet_pts_cache_clear(dev->cache);

  dev->capture.cur_idx = -1;
  dev->output.cur_idx = -1;
  
  /* Queue frames */
  for(i = 0; i < dev->capture.num_bufs; i++)
    {
    queue_frame_capture(dev, i);

    /* This is dirty but should work */
    while(gavl_hw_refcount(dev->capture.ctx, i))
      gavl_hw_video_frame_unref(dev->capture.ctx->frames[i].frame);
    }
  
  for(i = 0; i < dev->output.num_bufs; i++)
    {
    dev->output.bufs[i].flags &= ~GAVL_V4L2_BUFFER_FLAG_QUEUED;
    }

  stream_on(dev, dev->output.buf_type);
  stream_on(dev, dev->capture.buf_type);

  dev->decoder_delay = 0;
  
  for(i = 0; i < dev->output.num_bufs; i++)
    send_decoder_packet(dev);
  
  do_poll(dev, POLLIN, &pollev);

#if 0  
  fprintf(stderr, "Do poll resync: %d %d %d\n",
          !!(pollev & POLLIN), !!(pollev & POLLOUT), !!(pollev & POLLPRI));
  
  fprintf(stderr, "Resync done\n");
#endif
  }
#endif

static int64_t get_capture_pts(gavl_v4l2_device_t * dev, int flags, gavl_time_t v4l_pts)
  {
#if 0
  
  fprintf(stderr, "get_capture_pts: %"PRId64" %08x\n", v4l_pts, flags & V4L2_BUF_FLAG_TIMESTAMP_MASK);
  
  switch(flags & V4L2_BUF_FLAG_TIMESTAMP_MASK)
    {
    case V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC:
    case V4L2_BUF_FLAG_TIMESTAMP_COPY:
      return v4l_pts;
      break;
    default:
      if(!dev->timer)
        {
        dev->timer = gavl_timer_create();
        gavl_timer_start(dev->timer);
        }
      return gavl_timer_get(dev->timer);
      break;
    }
#else
  return v4l_pts;
#endif
  }

/* Ultra simple h.264 frame parser */

/* Minimal bit reader for Exp-Golomb decoding */
struct bit_reader {
const uint8_t *data;
size_t size;      /* size in bytes */
size_t pos;       /* position in bits */
  };

/* Returns the next bit (0 or 1), or -1 if the buffer is exhausted */
static int read_bit(struct bit_reader *br)
  {
  int bit;

  if ((br->pos >> 3) >= br->size)
    return -1;

  bit = (br->data[br->pos >> 3] >> (7 - (br->pos & 7))) & 1;
  br->pos++;
  return bit;
  }

/* Reads an unsigned Exp-Golomb coded value, returns -1 on error */
static int64_t read_ue(struct bit_reader *br)
  {
  int leading_zeros;
  int bit;
  int b;
  int i;
  int64_t value;

  leading_zeros = 0;
  while ((bit = read_bit(br)) == 0) {
  if (++leading_zeros > 31)
    return -1;
  }
  if (bit < 0)
    return -1;

  value = 0;
  for (i = 0; i < leading_zeros; i++) {
  b = read_bit(br);
  if (b < 0)
    return -1;
  value = (value << 1) | b;
  }
  return ((int64_t)1 << leading_zeros) - 1 + value;
  }


/* Returns 'I', 'P', 'B' or '?' for the first slice found in an Annex B buffer */
static int detect_h264_frame_type(const uint8_t *buf, size_t len)
  {
  size_t i;
  uint8_t nal_type;
  struct bit_reader br;
  int64_t slice_type;

  for (i = 0; i + 4 < len; i++)
    {
    /* Find start code 00 00 01 (also matches the tail of 00 00 00 01) */
    if (buf[i] != 0 || buf[i + 1] != 0 || buf[i + 2] != 1)
      continue;
    
    nal_type = buf[i + 3] & 0x1F;
    if (nal_type != 1 && nal_type != 5)
      continue;   /* skip SPS, PPS, SEI, AUD, ... */
    
    br.data = buf + i + 4;
    br.size = len - (i + 4);
    br.pos  = 0;
    
    if (read_ue(&br) < 0)               /* first_mb_in_slice */
      return '?';
    
    slice_type = read_ue(&br);          /* slice_type */
    if (slice_type < 0)
      return '?';
    
    switch (slice_type % 5)
      {
      case 0:  return GAVL_PACKET_TYPE_P;
      case 1:  return GAVL_PACKET_TYPE_B;
      case 2:  return GAVL_PACKET_TYPE_I | GAVL_PACKET_KEYFRAME;
      default: return 0;   /* SP / SI, practically unused */
      }
    }
  return 0;
  }

/* NAL unit types */
#define H264_NAL_TYPE_MASK  0x1F
#define H264_NAL_TYPE_SPS   7

static int parse_h264_header(const uint8_t *buf, size_t len, gavl_dictionary_t * dict)
  {
  int i;
  const uint8_t *nal;
    
  for(i = 0; i + 6 < len; i++)
    {
    /* Start code 00 00 01 (also matches the tail of 00 00 00 01) */
    if (buf[i] != 0 || buf[i + 1] != 0 || buf[i + 2] != 1)
      continue;
    
    nal = buf + i + 3;
    if((nal[0] & H264_NAL_TYPE_MASK) && H264_NAL_TYPE_SPS)
      {
      int profile_idc      = nal[1];
      int constraint_flags = nal[2];
      int level_idc        = nal[3];

      gavl_h264_get_profile_level(profile_idc,
                                  constraint_flags,
                                  level_idc, dict);
      return 1;
      }
    
    }
  return 0;
  }

static gavl_pixelformat_t parse_jpeg_header(const uint8_t *buf, size_t len)
  {
  size_t pos = 2; /* skip SOI */

  if (len < 4 || buf[0] != 0xFF || buf[1] != 0xD8)
    return GAVL_PIXELFORMAT_NONE;

  while (pos + 4 <= len)
    {
    uint8_t marker;
    size_t seg_len;
    
    if (buf[pos] != 0xFF)
      {
      pos++;
      continue;
      }
    marker = buf[pos + 1];
    
    /* Fill bytes and markers without a length field */
    if (marker == 0xFF)
      {
      pos++;
      continue;
      }

    if (marker == 0x00 || marker == 0x01 ||
      (marker >= 0xD0 && marker <= 0xD8))
      {
      pos += 2;
      continue;
      }
    
    if (marker == 0xDA || marker == 0xD9) /* SOS/EOI before SOF */
      return GAVL_PIXELFORMAT_NONE;
    
    seg_len = ((size_t)buf[pos + 2] << 8) | buf[pos + 3];

    /* SOF0..SOF15, excluding DHT (C4), JPG (C8) and DAC (CC) */
    if (marker >= 0xC0 && marker <= 0xCF &&
        marker != 0xC4 && marker != 0xC8 && marker != 0xCC)
      {
      const uint8_t *sof = buf + pos + 4;
      int ncomp;
      int h_y, v_y, h_c, v_c;
      
      if (pos + 4 + 6 > len)
        return GAVL_PIXELFORMAT_NONE;
#if 0
      if (height)
        *height = (sof[1] << 8) | sof[2];
      if (width)
        *width = (sof[3] << 8) | sof[4];
#endif
      ncomp = sof[5];
      
      if (ncomp == 1)
        return GAVL_GRAY_8;
      if (ncomp != 3 || pos + 4 + 6 + 3 * 3 > len)
        return GAVL_PIXELFORMAT_NONE;
      
      /* Component entries: id, sampling (H<<4 | V), quant table */
      h_y = sof[6 + 1] >> 4;
      v_y = sof[6 + 1] & 0x0F;
      h_c = sof[6 + 3 + 1] >> 4;
      v_c = sof[6 + 3 + 1] & 0x0F;
      
      if (h_c == 0 || v_c == 0)
        return GAVL_PIXELFORMAT_NONE;
      
      if(h_y == h_c && v_y == v_c)
        return GAVL_YUVJ_444_P;

      if(h_y == 2 * h_c && v_y == v_c)
        return GAVL_YUVJ_422_P;

      if(h_y == 2 * h_c && v_y == 2 * v_c)
        return GAVL_YUVJ_420_P;
#if 0
      if(h_y == h_c && v_y == 2 * v_c) return SUBSAMP_440;
      if(h_y == 4 * h_c && v_y == v_c) return SUBSAMP_411;
#endif
      return GAVL_PIXELFORMAT_NONE;
      }
    
    pos += 2 + seg_len;
    }
  return GAVL_PIXELFORMAT_NONE;
  }

static gavl_source_status_t read_packet_capture(void * priv, gavl_packet_t ** p)
  {
  int idx;
  gavl_v4l2_device_t * dev = priv;
  int events;
  int revents;

  int flags;
  gavl_time_t pts = 0;

  //  fprintf(stderr, "Read packet...");

  if((dev->capture.cur_idx >= 0) && (dev->capture.bufs[dev->capture.cur_idx].flags & GAVL_V4L2_BUFFER_FLAG_VALID))
    {
    if(p)
      {
      *p = &dev->capture.packet;
      // gavl_packet_copy(*p, &dev->capture.packet);
      (*p)->position = dev->capture.frame_counter++;
      dev->capture.bufs[dev->capture.cur_idx].flags &= ~GAVL_V4L2_BUFFER_FLAG_VALID;
      }
    
    return GAVL_SOURCE_OK;
    }
  
  done_buffer_capture(dev);

  events = POLLIN;

  // fprintf(stderr, "Poll...");
  
  if(!do_poll(dev, events, &revents) ||
     !(revents & POLLIN))
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "Got no packet");
    return GAVL_SOURCE_EOF;
    }

  //  fprintf(stderr, "Poll done\n");
  
  if((idx = dequeue_buffer(&dev->capture, V4L2_MEMORY_MMAP, &flags, &pts)) < 0)
    return GAVL_SOURCE_EOF;

  gavl_packet_init(&dev->capture.packet);
  
  dev->capture.packet.buf.buf = dev->capture.bufs[dev->capture.cur_idx].ptrs[0];
  dev->capture.packet.buf.len = dev->capture.bufs[dev->capture.cur_idx].bytesused;

  if(flags & V4L2_BUF_FLAG_KEYFRAME)
    {
    dev->capture.packet.flags |= GAVL_PACKET_KEYFRAME | GAVL_PACKET_TYPE_I;
    }
  else if(flags & V4L2_BUF_FLAG_PFRAME)
    {
    dev->capture.packet.flags |= GAVL_PACKET_TYPE_P;
    }
  else if(flags & V4L2_BUF_FLAG_BFRAME)
    {
    dev->capture.packet.flags |= GAVL_PACKET_TYPE_B;
    }
  /* Camera delivers H.264, driver passes it through */
  else if(dev->capture.ci.id == GAVL_CODEC_ID_H264)
    {
    dev->capture.packet.flags |= detect_h264_frame_type(dev->capture.packet.buf.buf,
                                                        dev->capture.packet.buf.len);
    }
  
  if(dev->capture.ci.id == GAVL_CODEC_ID_H264)
    {
    if(!(dev->flags & GOT_STREAM_FORMAT))
      {
      parse_h264_header(dev->capture.packet.buf.buf,
                        dev->capture.packet.buf.len,
                        gavl_stream_get_metadata_nc(dev->s));
      dev->flags |= GOT_STREAM_FORMAT;
      }
    }
  else if(dev->capture.ci.id == GAVL_CODEC_ID_JPEG)
    {
    if(!(dev->flags & GOT_STREAM_FORMAT))
      {
      dev->capture.format.pixelformat = parse_jpeg_header(dev->capture.packet.buf.buf,
                                                          dev->capture.packet.buf.len);      
      dev->flags |= GOT_STREAM_FORMAT;
      }
    }
  
  dev->capture.packet.pts = get_capture_pts(dev, flags, pts);
  
  // fprintf(stderr, "Dequeued buffer %d (%d bytes)\n", idx, dev->capture.packet.buf.len);
  //  gavl_packet_dump(&dev->capture.packet);

  if(p)
    {
    *p = &dev->capture.packet;
  //    gavl_packet_copy(*p, &dev->capture.packet);
    (*p)->position = dev->capture.frame_counter++;
    }
  else
    dev->capture.bufs[dev->capture.cur_idx].flags |= GAVL_V4L2_BUFFER_FLAG_VALID;

  
  return GAVL_SOURCE_OK;
  }

static gavl_source_status_t read_frame_capture(void * priv, gavl_video_frame_t ** frame)
  {
  gavl_v4l2_device_t * dev = priv;
  int flags;
  gavl_time_t pts = 0;
  int events, revents = 0;
  gavl_video_frame_t * f;
  
  if((dev->capture.cur_idx >= 0) &&
     (dev->capture.bufs[dev->capture.cur_idx].flags & GAVL_V4L2_BUFFER_FLAG_VALID))
    {
    if(frame)
      {
      *frame = dev->capture.ctx->frames[dev->capture.cur_idx].frame;
      dev->capture.bufs[dev->capture.cur_idx].flags &= ~GAVL_V4L2_BUFFER_FLAG_VALID;
      }
    return GAVL_SOURCE_OK;
    }

  if(!ensure_capture_frame(dev))
    return GAVL_SOURCE_EOF;
  
  events = POLLIN;

  //  fprintf(stderr, "Poll...");
  
  if(!do_poll(dev, events, &revents) || !(revents & POLLIN))
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "Got no frame for capturing");
    return GAVL_SOURCE_EOF;
    }
  
  if((dev->capture.cur_idx = dequeue_buffer(&dev->capture, V4L2_MEMORY_MMAP, &flags, &pts)) < 0)
    return GAVL_SOURCE_EOF;

  dev->capture.bufs[dev->capture.cur_idx].flags &= ~GAVL_V4L2_BUFFER_FLAG_QUEUED;
  
  f = dev->capture.ctx->frames[dev->capture.cur_idx].frame;
  gavl_hw_video_frame_ref(f);
  f->timestamp = get_capture_pts(dev, flags, pts);

  //  fprintf(stderr, "Got PTS: %"PRId64"\n", dev->capture.vframe->timestamp);
  
  if(frame)
    *frame = f;
  else
    dev->capture.bufs[dev->capture.cur_idx].flags |= GAVL_V4L2_BUFFER_FLAG_VALID;
  
  return GAVL_SOURCE_OK;
  }

static uint32_t parse_fourcc(const char * str)
  {
  if(strlen(str) == 4)
    return GAVL_MK_FOURCC(str[0], str[1], str[2], str[3]);
  else
    return strtoul(str, NULL, 0);
  }
                  

int gavl_v4l2_device_init_capture(gavl_v4l2_device_t * dev, gavl_dictionary_t * stream)
  {
  int caps = 0;
  uint32_t pixelformat;
  int ret = 0;
  const char * arg_w;
  const char * arg_h;
  const char * arg_pfmt;
  const char * arg_rate;
  
  dev->s = stream;

  if(gavl_dictionary_get_int(&dev->dev, GAVL_V4L2_CAPABILITIES, &caps) &&
     (caps & V4L2_CAP_VIDEO_CAPTURE_MPLANE))
    dev->capture.buf_type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
  else
    dev->capture.buf_type =  V4L2_BUF_TYPE_VIDEO_CAPTURE;
  
  //    fprintf(stderr, "Blupp 5\n");
  
  dev->capture.fmt.type = dev->capture.buf_type;
  dev->capture.parm.type = dev->capture.buf_type;
  
  if(my_ioctl(dev->fd, VIDIOC_G_FMT, &dev->capture.fmt) == -1)
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "VIDIOC_G_FMT failed: %s", strerror(errno));
    goto fail;
    }

  arg_w = gavl_dictionary_get_string(&dev->url_vars, "w");
  arg_h = gavl_dictionary_get_string(&dev->url_vars, "h");
  arg_pfmt = gavl_dictionary_get_string(&dev->url_vars, "pfmt");
  arg_rate = gavl_dictionary_get_string(&dev->url_vars, "rate");
    
  /* TODO: Configure format */
  if((arg_w && arg_h) || arg_pfmt)
    {
    if(dev->capture.buf_type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)
      {
      struct v4l2_pix_format_mplane * pix_mp = &dev->capture.fmt.fmt.pix_mp;
      if(arg_w)
        {
        pix_mp->width = atoi(arg_w);
        pix_mp->height = atoi(arg_h);
        }

      if(arg_pfmt)
        pix_mp->pixelformat = parse_fourcc(arg_pfmt);
      
      }
    else
      {
      struct v4l2_pix_format * pix = &dev->capture.fmt.fmt.pix;
      if(arg_w)
        {
        pix->width = atoi(arg_w);
        pix->height = atoi(arg_h);
        }

      if(arg_pfmt)
        pix->pixelformat = parse_fourcc(arg_pfmt);
      }
    }
  
  if(my_ioctl(dev->fd, VIDIOC_S_FMT, &dev->capture.fmt) == -1)
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "VIDIOC_S_FMT failed: %s", strerror(errno));
    goto fail;
    }

  if(my_ioctl(dev->fd, VIDIOC_G_FMT, &dev->capture.fmt) == -1)
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "VIDIOC_G_FMT failed: %s", strerror(errno));
    goto fail;
    }

  if(my_ioctl(dev->fd, VIDIOC_G_PARM, &dev->capture.parm) == -1)
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "VIDIOC_G_PARM failed: %s", strerror(errno));
    goto fail;
    }
  
  if(IS_PLANAR(dev->capture.buf_type))
    pixelformat = dev->capture.fmt.fmt.pix_mp.pixelformat;
  else
    pixelformat = dev->capture.fmt.fmt.pix.pixelformat;
  
  dev->capture.ci.id = gavl_v4l2_pix_fmt_to_codec_id(pixelformat);

#if 0  
  fprintf(stderr, "Video pixelformat %c%c%c%c\n",
          (pixelformat) & 0xff,
          (pixelformat >> 8) & 0xff,
          (pixelformat >> 16) & 0xff,
          (pixelformat >> 24) & 0xff);
#endif
  if(dev->capture.ci.id != GAVL_CODEC_ID_NONE)
    {
    format_v4l2_to_gavl(&dev->capture.fmt,
                        &dev->capture.parm,
                        &dev->capture.format,
                        dev->capture.buf_type);

    if(dev->capture.ci.id == GAVL_CODEC_ID_EXTENDED)
      {
      dev->capture.ci.codec_tag = pixelformat;
      }
    
    gavl_stream_set_compression_info(stream, &dev->capture.ci);
    }
  else
    {
    format_v4l2_to_gavl(&dev->capture.fmt,
                        &dev->capture.parm,
                        &dev->capture.format,
                        dev->capture.buf_type);
    //    gavl_video_format_dump(&dev->capture.format);
    //    dev->capture.format.hwctx = dev->hwctx;
    }
  
  gavl_video_format_copy(gavl_stream_get_video_format_nc(stream),
                         &dev->capture.format);

  
  ret = 1;
  fail:
  
  return ret;
  }

int gavl_v4l2_device_start_capture(gavl_v4l2_device_t * dev)
  {
  gavl_stream_stats_t stats;

  //#if 1
  int i;
  /* Request buffers */
  if(!(dev->capture.num_bufs = request_buffers_mmap(&dev->capture, 8)))
    return 0;

  if(dev->capture.ci.id == GAVL_CODEC_ID_NONE)
    init_frame_pool(&dev->capture);
  
  /* Queue frames */
  for(i = 0; i < dev->capture.num_bufs; i++)
    queue_frame_capture(dev, i);

  init_capture_context(dev);
  
  
  if(dev->capture.ci.id == GAVL_CODEC_ID_NONE)
    {
    for(i = 0; i < dev->capture.num_bufs; i++)
      sem_post(&dev->capture.ctx->reftab->free_buffers);
    }
  // #endif


  
  gavl_stream_stats_init(&stats);
  
  if(!stream_on(dev, dev->capture.buf_type))
    return 0;
  
  /* Peek frames and set initial timestamps */
  if(dev->capture.ci.id != GAVL_CODEC_ID_NONE)
    {
    read_packet_capture(dev, NULL);
    stats.pts_start = dev->capture.packet.pts;
    }
  else
    {
    gavl_video_frame_t * f;
    if(!read_frame_capture(dev, NULL))
      return 0;
    f = dev->capture.ctx->frames[dev->capture.cur_idx].frame;
    stats.pts_start = f->timestamp;
    }
  gavl_stream_set_stats(dev->s, &stats);  

  gavl_video_format_copy(gavl_stream_get_video_format_nc(dev->s), &dev->capture.format);

  /* Create sources */
  if(dev->capture.ci.id != GAVL_CODEC_ID_NONE)
    {
    /* Compressed capture */
    //    dev->psrc_priv = gavl_packet_source_create(read_packet_capture, dev, GAVL_SOURCE_SRC_ALLOC, dev->s);
    dev->psrc_priv = gavl_packet_source_create(read_packet_capture, dev, 0, dev->s);
    }
  else
    {
    /* Uncompressed capture */
    dev->vsrc_priv = gavl_video_source_create(read_frame_capture, dev, GAVL_SOURCE_SRC_ALLOC,
                                              &dev->capture.format);
    
    }
  
  return 1;
  }

static const str_int_map_t h264_profiles[] =
  {
    { GAVL_META_H264_PROFILE_BASELINE,                  V4L2_MPEG_VIDEO_H264_PROFILE_BASELINE },
    { GAVL_META_H264_PROFILE_CONSTRAINED_BASELINE,      V4L2_MPEG_VIDEO_H264_PROFILE_CONSTRAINED_BASELINE },
    { GAVL_META_H264_PROFILE_MAIN,                      V4L2_MPEG_VIDEO_H264_PROFILE_MAIN },
    { GAVL_META_H264_PROFILE_EXTENDED,                  V4L2_MPEG_VIDEO_H264_PROFILE_EXTENDED },
    { GAVL_META_H264_PROFILE_HIGH,                      V4L2_MPEG_VIDEO_H264_PROFILE_HIGH },
    { GAVL_META_H264_PROFILE_HIGH_10,                   V4L2_MPEG_VIDEO_H264_PROFILE_HIGH_10 },
    { GAVL_META_H264_PROFILE_HIGH_422,                  V4L2_MPEG_VIDEO_H264_PROFILE_HIGH_422 },
    { GAVL_META_H264_PROFILE_HIGH_444_PREDICTIVE,       V4L2_MPEG_VIDEO_H264_PROFILE_HIGH_444_PREDICTIVE },
    { GAVL_META_H264_PROFILE_HIGH_10_INTRA,             V4L2_MPEG_VIDEO_H264_PROFILE_HIGH_10_INTRA },
    { GAVL_META_H264_PROFILE_HIGH_422_INTRA,            V4L2_MPEG_VIDEO_H264_PROFILE_HIGH_422_INTRA },
    { GAVL_META_H264_PROFILE_HIGH_444_INTRA,            V4L2_MPEG_VIDEO_H264_PROFILE_HIGH_444_INTRA },
    { GAVL_META_H264_PROFILE_CAVLC_444_INTRA,           V4L2_MPEG_VIDEO_H264_PROFILE_CAVLC_444_INTRA },
    { GAVL_META_H264_PROFILE_SCALABLE_BASELINE,         V4L2_MPEG_VIDEO_H264_PROFILE_SCALABLE_BASELINE },
    { GAVL_META_H264_PROFILE_SCALABLE_HIGH,             V4L2_MPEG_VIDEO_H264_PROFILE_SCALABLE_HIGH },
    { GAVL_META_H264_PROFILE_SCALABLE_HIGH_INTRA,       V4L2_MPEG_VIDEO_H264_PROFILE_SCALABLE_HIGH_INTRA },
    { GAVL_META_H264_PROFILE_STEREO_HIGH,               V4L2_MPEG_VIDEO_H264_PROFILE_STEREO_HIGH },
    { GAVL_META_H264_PROFILE_MULTIVIEW_HIGH,            V4L2_MPEG_VIDEO_H264_PROFILE_MULTIVIEW_HIGH },
    { GAVL_META_H264_PROFILE_CONSTRAINED_HIGH,          V4L2_MPEG_VIDEO_H264_PROFILE_CONSTRAINED_HIGH },
    { /* */ }
  };


static const str_int_map_t h264_levels[] =
  {
    { "1", V4L2_MPEG_VIDEO_H264_LEVEL_1_0 },
    { "1b",  V4L2_MPEG_VIDEO_H264_LEVEL_1B  },
    { "1.1", V4L2_MPEG_VIDEO_H264_LEVEL_1_1 },
    { "1.2", V4L2_MPEG_VIDEO_H264_LEVEL_1_2 },
    { "1.3", V4L2_MPEG_VIDEO_H264_LEVEL_1_3 },
    { "2", V4L2_MPEG_VIDEO_H264_LEVEL_2_0 },
    { "2.1", V4L2_MPEG_VIDEO_H264_LEVEL_2_1 },
    { "2.2", V4L2_MPEG_VIDEO_H264_LEVEL_2_2 },
    { "3", V4L2_MPEG_VIDEO_H264_LEVEL_3_0 },
    { "3.1", V4L2_MPEG_VIDEO_H264_LEVEL_3_1 },
    { "3.2", V4L2_MPEG_VIDEO_H264_LEVEL_3_2 },
    { "4", V4L2_MPEG_VIDEO_H264_LEVEL_4_0 },
    { "4.1", V4L2_MPEG_VIDEO_H264_LEVEL_4_1 },
    { "4.2", V4L2_MPEG_VIDEO_H264_LEVEL_4_2 },
    { "5", V4L2_MPEG_VIDEO_H264_LEVEL_5_0 },
    { "5.1", V4L2_MPEG_VIDEO_H264_LEVEL_5_1 },
    { "5.2", V4L2_MPEG_VIDEO_H264_LEVEL_5_2 },
    { "6", V4L2_MPEG_VIDEO_H264_LEVEL_6_0 },
    { "6.1", V4L2_MPEG_VIDEO_H264_LEVEL_6_1 },
    { "6.2", V4L2_MPEG_VIDEO_H264_LEVEL_6_2 },
    { /* End */                             }
  };

static const str_int_map_t h265_profiles[] =
  {
    { GAVL_META_H265_PROFILE_MAIN,       V4L2_MPEG_VIDEO_HEVC_PROFILE_MAIN    },
    { GAVL_META_H265_PROFILE_MAIN_10,    V4L2_MPEG_VIDEO_HEVC_PROFILE_MAIN_10 },
    { GAVL_META_H265_PROFILE_MAIN_STILL, V4L2_MPEG_VIDEO_HEVC_PROFILE_MAIN_STILL_PICTURE },
    { /* */ }
  };

static const str_int_map_t h265_levels[] =
  {
    { "1",   V4L2_MPEG_VIDEO_HEVC_LEVEL_1   },
    { "2",   V4L2_MPEG_VIDEO_HEVC_LEVEL_2   },
    { "2.1", V4L2_MPEG_VIDEO_HEVC_LEVEL_2_1 },
    { "3",   V4L2_MPEG_VIDEO_HEVC_LEVEL_3   },
    { "3.1", V4L2_MPEG_VIDEO_HEVC_LEVEL_3_1 },
    { "4",   V4L2_MPEG_VIDEO_HEVC_LEVEL_4   },
    { "4.1", V4L2_MPEG_VIDEO_HEVC_LEVEL_4_1 },
    { "5",   V4L2_MPEG_VIDEO_HEVC_LEVEL_5   },
    { "5.1", V4L2_MPEG_VIDEO_HEVC_LEVEL_5_1 },
    { "5.2", V4L2_MPEG_VIDEO_HEVC_LEVEL_5_2 },
    { "6",   V4L2_MPEG_VIDEO_HEVC_LEVEL_6   },
    { "6.1", V4L2_MPEG_VIDEO_HEVC_LEVEL_6_1 },
    { "6.2", V4L2_MPEG_VIDEO_HEVC_LEVEL_6_2 },
    { /* */ }
  };

static const str_int_map_t mpeg2_profiles[] =
  {
    //    { GAVL_META_MPEG2_PROFILE_422, 
    { GAVL_META_MPEG2_PROFILE_HIGH,               V4L2_MPEG_VIDEO_MPEG2_PROFILE_HIGH },
    { GAVL_META_MPEG2_PROFILE_SPATIALLY_SCALABLE, V4L2_MPEG_VIDEO_MPEG2_PROFILE_SPATIALLY_SCALABLE },
    { GAVL_META_MPEG2_PROFILE_SNR_SCALABLE,       V4L2_MPEG_VIDEO_MPEG2_PROFILE_SNR_SCALABLE },
    { GAVL_META_MPEG2_PROFILE_MAIN,               V4L2_MPEG_VIDEO_MPEG2_PROFILE_MAIN },
    { GAVL_META_MPEG2_PROFILE_SIMPLE,             V4L2_MPEG_VIDEO_MPEG2_PROFILE_SIMPLE },
    { }
  };

static const str_int_map_t mpeg2_levels[] =
  {
    { GAVL_META_MPEG2_LEVEL_HIGH,     V4L2_MPEG_VIDEO_MPEG2_LEVEL_HIGH },
    { GAVL_META_MPEG2_LEVEL_HIGH1440, V4L2_MPEG_VIDEO_MPEG2_LEVEL_HIGH_1440 },
    { GAVL_META_MPEG2_LEVEL_MAIN,     V4L2_MPEG_VIDEO_MPEG2_LEVEL_MAIN },
    { GAVL_META_MPEG2_LEVEL_LOW,      V4L2_MPEG_VIDEO_MPEG2_LEVEL_LOW },
    { }
  };

static const str_int_map_t mpeg4_profiles[] =
  {
    { GAVL_META_MPEG4_PROFILE_SIMPLE,          V4L2_MPEG_VIDEO_MPEG4_PROFILE_SIMPLE },
    { GAVL_META_MPEG4_PROFILE_ADVANCED_SIMPLE, V4L2_MPEG_VIDEO_MPEG4_PROFILE_ADVANCED_SIMPLE },
    { GAVL_META_MPEG4_PROFILE_CORE,            V4L2_MPEG_VIDEO_MPEG4_PROFILE_CORE },
    { GAVL_META_MPEG4_PROFILE_SIMPLE_SCALABLE, V4L2_MPEG_VIDEO_MPEG4_PROFILE_SIMPLE_SCALABLE },
    { GAVL_META_MPEG4_PROFILE_ADVANCED_CODING, V4L2_MPEG_VIDEO_MPEG4_PROFILE_ADVANCED_CODING_EFFICIENCY },
    { }
  };

static const str_int_map_t mpeg4_levels[] =
  {
    { "0", V4L2_MPEG_VIDEO_MPEG4_LEVEL_0	},
    //{ "", V4L2_MPEG_VIDEO_MPEG4_LEVEL_0B },
    { "1", V4L2_MPEG_VIDEO_MPEG4_LEVEL_1 },
    { "2", V4L2_MPEG_VIDEO_MPEG4_LEVEL_2 },
    { "3", V4L2_MPEG_VIDEO_MPEG4_LEVEL_3 },
    //    { "", V4L2_MPEG_VIDEO_MPEG4_LEVEL_3B },
    { "4", V4L2_MPEG_VIDEO_MPEG4_LEVEL_4 },
    { "5", V4L2_MPEG_VIDEO_MPEG4_LEVEL_5 },
    { }
  };

static int str_to_int(const str_int_map_t * map,
                      const char * str, int * ret)
  {
  int idx = 0;
  while(map[idx].gavl)
    {
    if(!strcmp(map[idx].gavl, str))
      {
      *ret = map[idx].v4l2;
      return 1;
      }
    idx++;
    }
  return 0;
  }

static int check_str(const gavl_v4l2_device_t * dev,
                      const char * str,
                      const str_int_map_t * map,
                      int control_id, int profile)
  {
  int id = 0;
  const gavl_v4l2_control_t * ctrl;
  char * var = profile ? "profile" : "level";
  
  if(!str_to_int(map, str, &id))
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "Unknown %s: %s", var,
             str);
    return 0;
    }
  
  if(!(ctrl = control_by_id(dev, control_id)))
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "Control for %s missing", var);
    return 0;
    }
  
  if(!item_by_id(ctrl, id))
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "%s %s not supported", var, str);
    return 0;
    }
  return 1;
  }

static int check_compat(const gavl_dictionary_t * device,
                        const gavl_dictionary_t * dict, gavl_codec_id_t codec_id)
  {
  const char * profile;
  const char * level;
  int ret = 0;
  gavl_v4l2_device_t * dev = NULL;
  
  if(dict)
    {
    gavl_compression_info_t ci;
    gavl_compression_info_init(&ci);
    if(!gavl_stream_get_compression_info(dict, &ci))
      goto fail;
    codec_id = ci.id;
    gavl_compression_info_free(&ci);
    } 
  
  if(!(dict = gavl_stream_get_metadata(dict)))
    goto fail;
  
  if(!(profile = gavl_dictionary_get_string(dict, GAVL_META_PROFILE)))
    goto fail;

  if(!(level = gavl_dictionary_get_string(dict, GAVL_META_LEVEL)))
    goto fail;

  dev = gavl_v4l2_device_open(device, NULL);
  
  switch(codec_id)
    {
    case GAVL_CODEC_ID_JPEG:
      /* Always supoported? */
      break;
    case GAVL_CODEC_ID_MPEG2:
      if(!check_str(dev, profile, mpeg2_profiles,
                    V4L2_CID_MPEG_VIDEO_MPEG2_PROFILE, 1) ||
         !check_str(dev, level, mpeg2_levels,
                    V4L2_CID_MPEG_VIDEO_MPEG2_LEVEL, 0))
        goto fail;
      break;
    case GAVL_CODEC_ID_MPEG4_ASP:
      if(!check_str(dev, profile, mpeg4_profiles,
                    V4L2_CID_MPEG_VIDEO_MPEG4_PROFILE, 1) ||
         !check_str(dev, level, mpeg4_levels,
                    V4L2_CID_MPEG_VIDEO_MPEG4_LEVEL, 0))
        goto fail;
      break;
    case GAVL_CODEC_ID_H264:
      if(!check_str(dev, profile, h264_profiles,
                    V4L2_CID_MPEG_VIDEO_H264_PROFILE, 1) ||
         !check_str(dev, level, h264_levels,
                    V4L2_CID_MPEG_VIDEO_H264_LEVEL, 0))
        goto fail;
      break;
    case GAVL_CODEC_ID_H265:
      if(!check_str(dev, profile, h265_profiles,
                    V4L2_CID_MPEG_VIDEO_HEVC_PROFILE, 1) ||
         !check_str(dev, level, h265_levels,
                    V4L2_CID_MPEG_VIDEO_HEVC_LEVEL, 0))
        goto fail;

    default:
      goto fail;
      break;
    }

  ret = 1;
  fail:

  if(dev)
    gavl_v4l2_device_close(dev);
  
  return ret;
  }

int gavl_v4l2_device_init_decoder(gavl_v4l2_device_t * dev, gavl_dictionary_t * stream,
                                  gavl_packet_source_t * psrc)
  {
  int format_packets = 0;
  int i;
  
  int caps = 0;
  int ret = 0;
  gavl_video_format_t * gavl_format;
  gavl_stream_stats_t stats;
  
  int pollev = 0;
  
  int max_packet_size;
  struct v4l2_event_subscription sub;
  int packets_to_send;

  int num;
  
  struct v4l2_cropcap cropcap;

  //  fprintf(stderr, "gavl_v4l2_device_init_decoder\n");
  //  gavl_dictionary_dump(stream, 2);

  gavl_format = gavl_stream_get_video_format_nc(stream);

  
  dev->timescale = gavl_format->timescale;

  dev->psrc_src = psrc;
  
  dev->cache = gavl_packet_pts_cache_create(2*MAX_BUFFERS);

  /* Subscribe to events */
  
  memset(&sub, 0, sizeof(sub));

  if(!gavl_stream_get_compression_info(stream, &dev->output.ci))
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "Got no compression info");
    goto fail;
    }
  
  sub.type = V4L2_EVENT_EOS;
  if(my_ioctl(dev->fd, VIDIOC_SUBSCRIBE_EVENT, &sub) == -1)
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "VIDIOC_SUBSCRIBE_EVENT V4L2_EVENT_EOS failed: %s",
             strerror(errno));
    goto fail;
    }

  sub.type = V4L2_EVENT_SOURCE_CHANGE;
  if(my_ioctl(dev->fd, VIDIOC_SUBSCRIBE_EVENT, &sub) == -1)
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "VIDIOC_SUBSCRIBE_EVENT V4L2_EVENT_SOURCE_CHANGE failed: %s",
             strerror(errno));
    goto fail;
    }
    
  gavl_stream_stats_init(&stats);
  gavl_stream_get_stats(stream, &stats);

  gavl_video_format_set_frame_size(gavl_format, 16, 16);
  
  if(stats.size_max > 0)
    max_packet_size = stats.size_max + 128;
  else
    max_packet_size = (gavl_format->frame_width * gavl_format->frame_width * 3) / 4 + 128;
  
  memset(&dev->output.fmt, 0, sizeof(dev->output.fmt));

  /* */
  
  if(gavl_dictionary_get_int(&dev->dev, GAVL_V4L2_CAPABILITIES, &caps) &&
     (caps & V4L2_CAP_VIDEO_M2M_MPLANE))
    {
    dev->output.buf_type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    dev->capture.buf_type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    
    //    fprintf(stderr, "Using planar API\n");

    dev->output.fmt.type = dev->output.buf_type;
          
    //    fmt.fmt.pix_mp.width = gavl_format->image_width;
    //    fmt.fmt.pix_mp.height = gavl_format->image_height;
    
    dev->output.fmt.fmt.pix_mp.pixelformat = gavl_v4l2_codec_id_to_pix_fmt(dev->output.ci.id);
    dev->output.fmt.fmt.pix_mp.colorspace = V4L2_COLORSPACE_DEFAULT;
    dev->output.fmt.fmt.pix_mp.field      = V4L2_FIELD_NONE;
    
    dev->output.fmt.fmt.pix_mp.num_planes = 1;

    dev->output.fmt.fmt.pix_mp.plane_fmt[0].sizeimage = max_packet_size;
    //fmt.fmt.pix_mp.plane_fmt[0].bytesperline = 0;
    
    }
  else
    {
    dev->output.buf_type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    dev->capture.buf_type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    
    /* Untested */
    dev->output.fmt.type = dev->output.buf_type;
    
    //    fmt.fmt.pix.width = gavl_format->image_width;
    //    fmt.fmt.pix.height = gavl_format->image_height;

    dev->output.fmt.fmt.pix.pixelformat = gavl_v4l2_codec_id_to_pix_fmt(dev->output.ci.id);
    dev->output.fmt.fmt.pix.colorspace = V4L2_COLORSPACE_DEFAULT;
    dev->output.fmt.fmt.pix.sizeimage = max_packet_size;
    dev->output.fmt.fmt.pix.field      = V4L2_FIELD_NONE;
    }
  
  if(my_ioctl(dev->fd, VIDIOC_S_FMT, &dev->output.fmt) == -1)
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "VIDIOC_S_FMT failed: %s", strerror(errno));
    goto fail;
    }


  if(dev->output.ci.flags & GAVL_COMPRESSION_HAS_P_FRAMES)
    num = DECODER_NUM_PACKETS;
  else
    num = 1;
  
  if(!(dev->output.num_bufs = request_buffers_mmap(&dev->output, num)))
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "Requesting buffers failed");
    goto fail;
    }

  packets_to_send = dev->output.num_bufs;
  
  /* */

  /* Queue header */
  if(!stream_on(dev, dev->output.buf_type))
    goto fail;
        
  if(dev->output.ci.codec_header.len)
    {
    gavl_packet_t * p;

#ifdef DUMP_EXTRADATA
    fprintf(stderr, "Sending global header %d bytes\n", ci.codec_header.len);
    gavl_hexdump(ci.codec_header.buf, ci.codec_header.len, 16);
#endif

    p = gavl_v4l2_device_get_packet_write(dev);

    gavl_buffer_reset(&p->buf);
    gavl_buffer_append(&p->buf, &dev->output.ci.codec_header);
    
    if(gavl_v4l2_device_put_packet_write(dev) != GAVL_SINK_OK)
      goto fail;

    //    gavl_time_delay(&t);
    
    packets_to_send--;
    }
  else
    {
    if(!send_decoder_packet(dev))
      fprintf(stderr, "sending decoder packet failed\n");
    }
  

#if 0  
  for(i = 0; i < packets_to_send; i++)
    {
    if(!send_decoder_packet(dev))
      fprintf(stderr, "sending decoder packet failed\n");
    }
#endif
  
  memset(&cropcap, 0, sizeof(cropcap));
  cropcap.type = dev->output.buf_type;
  
  if(my_ioctl(dev->fd, VIDIOC_CROPCAP, &cropcap) == 0)
    {
    struct v4l2_crop crop;
    
    fprintf(stderr, "Setting crop\n");
        
    crop.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    crop.c = cropcap.defrect; /* reset to default */

    if(my_ioctl(dev->fd, VIDIOC_S_CROP, &crop) == -1)
      {
      gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "VIDIOC_S_CROP failed: %s", strerror(errno));
      goto fail;
      }
    }
  
  /* Get format */

  memset(&dev->capture.fmt, 0, sizeof(dev->capture.fmt));
  
  dev->capture.fmt.type = dev->capture.buf_type;
  
  if(my_ioctl(dev->fd, VIDIOC_G_FMT, &dev->capture.fmt) == -1)
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "VIDIOC_G_FMT failed: %s", strerror(errno));
    goto fail;
    }
  
  //  dump_fmt(dev, &fmt);
  
  if(IS_PLANAR(dev->capture.buf_type))
    {
    gavl_format->pixelformat = gavl_v4l2_pix_fmt_to_pixelformat(dev->capture.fmt.fmt.pix_mp.pixelformat,
                                                                dev->capture.fmt.fmt.pix_mp.quantization);
    }
  else
    {
    gavl_format->pixelformat = gavl_v4l2_pix_fmt_to_pixelformat(dev->capture.fmt.fmt.pix.pixelformat,
                                                                dev->capture.fmt.fmt.pix.quantization);
    }

  if(gavl_format->pixelformat == GAVL_PIXELFORMAT_NONE)
    {
    /* TODO: Negotiate format */
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "Got no decodable pixelformat");
    goto fail;
    }

  
  /* Wait for source_change event */

  while(!(dev->flags & DECODER_HAVE_FORMAT) && (format_packets < DECODER_NUM_PACKETS))
    {
    do_poll(dev, POLLOUT | POLLPRI, &pollev);

    // fprintf(stderr, "Polled: %d %d %d\n", !!(pollev & POLLPRI), !!(pollev & POLLOUT), !!(pollev & POLLIN));
    
    if(pollev & POLLPRI)
      handle_decoder_event(dev);
    
    else if(pollev & POLLOUT)
      {
      if(!send_decoder_packet(dev) || (dev->flags & DECODER_SENT_EOS))
        {
        gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "EOF during decoder initialization (sent %d packets)", format_packets);
        goto fail;
        }


      //      gavl_time_delay(&t);
      format_packets++;
      }
    }
  
  if(!(dev->flags & DECODER_HAVE_FORMAT))
    {
    /* Poll specifically for events */
    do_poll(dev, POLLPRI, &pollev);
    if(pollev & POLLPRI)
      handle_decoder_event(dev);

    if(!(dev->flags & DECODER_HAVE_FORMAT))
      {
      gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "Couldn't get decoder format after sending %d packets", format_packets);
      goto fail;
      }
    }
  
  gavl_log(GAVL_LOG_INFO, LOG_DOMAIN, "Got decoder format after sending %d packets", format_packets);
  
  //  fprintf(stderr, "Do poll init: %d %d %d\n",
  //          !!(pollev & POLLIN), !!(pollev & POLLOUT), !!(pollev & POLLPRI));
  
  //  handle_decoder_event(dev);
  
  
  gavl_format->hwctx = dev->capture.ctx;
  gavl_video_format_copy(&dev->capture.format, gavl_format);

  init_capture_context(dev);
  init_output_context(dev);
  
  init_frame_pool(&dev->capture);

  for(i = 0; i < dev->capture.num_bufs; i++)
    sem_post(&dev->capture.ctx->reftab->free_buffers);
  
  dev->vsrc_priv = gavl_video_source_create(get_frame_decoder, dev,
                                            GAVL_SOURCE_SRC_ALLOC,
                                            gavl_format);
  
  ret = 1;
  fail:
 
  return ret;
  }

/* Generic video sink functions. Can hopefully be used by converters, encoders and outputs. */


static gavl_video_frame_t * sink_get_func_mmap(void * priv)
  {
  gavl_v4l2_device_t * dev = priv;
  if(!get_buffer_output(dev))
    return NULL;
  return dev->output.ctx->frames[dev->output.cur_idx].frame;
  }

#if 0
static gavl_sink_status_t sink_put_func_dmabuf(void * priv, gavl_video_frame_t * frame)
  {
  struct v4l2_buffer buf;
  gavl_video_frame_t * dma_frame;
  gavl_v4l2_device_t * dev = priv;

  gavl_dmabuf_video_frame_t * dmabuf;
  
  if(!gavl_hw_ctx_transfer_video_frame(frame, dev->hwctx_dmabuf, &dma_frame,
                                       &dev->output.format))
    return GAVL_SINK_ERROR;

  dmabuf = dma_frame->storage;
  
  memset(&buf, 0, sizeof buf);
  buf.type = dev->output.buf_type;
  buf.memory = V4L2_MEMORY_DMABUF;
  buf.index = dev->output.current_buf->buf.index;

  buf.m.fd = dmabuf->buffers[0].fd;
  
  dev->output.current_buf->flags |= GAVL_V4L2_BUFFER_FLAG_QUEUED;

  if(!(dev->flags & OUTPUT_STREAM_ON))
    {
    if(!stream_on(dev, dev->output.buf_type))
      return GAVL_SINK_ERROR;
    }
  
  
  return GAVL_SINK_OK;
  }

static gavl_sink_status_t sink_put_func_dmabuf_planar(void * priv, gavl_video_frame_t * frame)
  {
  struct v4l2_buffer buf;
  int num_planes;
  gavl_video_frame_t * dma_frame;
  gavl_v4l2_device_t * dev = priv;
  gavl_dmabuf_video_frame_t * dmabuf;
  int i;
  struct v4l2_plane planes[VIDEO_MAX_PLANES];


  num_planes = gavl_pixelformat_num_planes(dev->output.format.pixelformat);
  
  if(!gavl_hw_ctx_transfer_video_frame(frame, dev->hwctx_dmabuf, &dma_frame,
                                       &dev->output.format))
    return GAVL_SINK_ERROR;

  dmabuf = dma_frame->storage;

  memset(&buf, 0, sizeof buf);
  buf.type = dev->output.buf_type;
  buf.memory = V4L2_MEMORY_DMABUF;
  buf.index = dev->output.current_buf->buf.index;
  buf.m.planes = planes;
  buf.length = num_planes;
  
  for(i = 0; i < num_planes; i++)
    {
    buf.m.planes[i].m.fd = dmabuf->buffers[i].fd;
    }

  if(!(dev->flags & OUTPUT_STREAM_ON))
    {
    if(!stream_on(dev, dev->output.buf_type))
      return GAVL_SINK_ERROR;
    }
  
  dev->output.current_buf->flags |= GAVL_V4L2_BUFFER_FLAG_QUEUED;
  return GAVL_SINK_OK;
  }
#endif

static gavl_sink_status_t sink_put_func_mmap_planar(void * priv, gavl_video_frame_t * frame)
  {
  int i;
  gavl_v4l2_device_t * dev = priv;

  set_buf_pts(&dev->output.bufs[dev->output.cur_idx].buf, frame->timestamp);
  
  for(i = 0; i < dev->output.fmt.fmt.pix_mp.num_planes; i++)
    dev->output.bufs[dev->output.cur_idx].buf.m.planes[i].bytesused = dev->output.fmt.fmt.pix_mp.plane_fmt[i].sizeimage;

  dev->output.bufs[dev->output.cur_idx].buf.flags = 0;
  
  
  //  buf.length = num_planes;
  //  buf.type = dev->output.buf_type;
  //  buf.memory = V4L2_MEMORY_MMAP;
  //  buf.index =  dev->output.current_buf->buf.index;
  //  buf.m.planes = planes;
  dev->output.bufs[dev->output.cur_idx].buf.sequence = dev->output.frame_counter++;

  //  buf.length = 1;

  if(my_ioctl(dev->fd, VIDIOC_QBUF, &dev->output.bufs[dev->output.cur_idx].buf) == -1)
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "VIDIOC_QBUF failed for output: %s", strerror(errno));
    return GAVL_SINK_ERROR;
    }
#ifdef DUMP_QUEUE
    gavl_dprintf("Queued buf %d\n", dev->output.bufs[dev->output.cur_idx].buf.index);
#endif

  if(!(dev->flags & OUTPUT_STREAM_ON))
    {
    if(!stream_on(dev, dev->output.buf_type))
      return GAVL_SINK_ERROR;
    }
  
  dev->output.bufs[dev->output.cur_idx].flags |= GAVL_V4L2_BUFFER_FLAG_QUEUED;
  dev->output.cur_idx = -1;
  return GAVL_SINK_OK;
  
  }

static gavl_sink_status_t sink_put_func_mmap(void * priv, gavl_video_frame_t * frame)
  {
  gavl_v4l2_device_t * dev = priv;

  gavl_v4l2_buffer_t * current_buf = &dev->output.bufs[dev->output.cur_idx];
  
  /* Queue buffer */
  current_buf->buf.flags = 0;
  current_buf->buf.field = V4L2_FIELD_NONE;
  current_buf->buf.sequence = dev->output.frame_counter++;
  current_buf->buf.bytesused = dev->output.fmt.fmt.pix.sizeimage;
  set_buf_pts(&current_buf->buf, frame->timestamp);
  
  if(my_ioctl(dev->fd, VIDIOC_QBUF, &current_buf->buf) == -1)
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "VIDIOC_QBUF failed for output: %s", strerror(errno));
    return GAVL_SINK_ERROR;
    }
#ifdef DUMP_QUEUE
    gavl_dprintf("Queued buf %d\n", current_buf->buf.index);
#endif

  if(!(dev->flags & OUTPUT_STREAM_ON))
    {
    if(!stream_on(dev, dev->output.buf_type))
      return GAVL_SINK_ERROR;
    }
  
  current_buf->flags |= GAVL_V4L2_BUFFER_FLAG_QUEUED;
  dev->output.cur_idx = -1;
  return GAVL_SINK_OK;
  }

#if 1
static int init_video_output(gavl_v4l2_device_t * dev,
                             gavl_video_format_t * fmt, int num_bufs)
  {
#if 0
  int pixfmt_conversion;
#endif
  gavl_video_sink_get_func get_func = NULL;
  gavl_video_sink_put_func put_func = NULL;
  gavl_pixelformat_t pfmt;
  
  if(!dev->sink_pixelformats)
    dev->sink_pixelformats = query_pixelformats(dev->fd, dev->output.buf_type);
  
  pfmt = gavl_pixelformat_get_best(fmt->pixelformat, dev->sink_pixelformats, NULL);

#if 0
  if(fmt->pixelformat != pfmt)
    pixfmt_conversion = 1;
#endif
  
  fmt->pixelformat = pfmt;
  fmt->timescale = GAVL_TIME_SCALE;
  
  format_gavl_to_v4l2(fmt, &dev->output.fmt, dev->output.buf_type);
  gavl_video_format_copy(&dev->output.format, fmt);

  dev->output.fmt.type = dev->output.buf_type;
  
  if(my_ioctl(dev->fd, VIDIOC_S_FMT, &dev->output.fmt) == -1)
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "VIDIOC_S_FMT failed: %s", strerror(errno));
    goto fail;
    }
  
  format_v4l2_to_gavl(&dev->output.fmt, NULL, fmt, dev->output.buf_type);
  
#if 1 // Not needed?
  dev->output.fmt.type = dev->output.buf_type;
  if(my_ioctl(dev->fd, VIDIOC_G_FMT, &dev->output.fmt) == -1)
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "VIDIOC_G_FMT failed: %s", strerror(errno));
    goto fail;
    }
#endif
  
  /* Initialize sink for mmap */
  if(!put_func)
    {
    get_func = sink_get_func_mmap;
    if(dev->output.buf_type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE)
      put_func = sink_put_func_mmap_planar;
    else
      put_func = sink_put_func_mmap;

    if(!(dev->output.num_bufs = request_buffers_mmap(&dev->output, num_bufs)))
      {
      gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "Requesting buffers failed");
      goto fail;
      }
    init_frame_pool(&dev->output);
    }

  gavl_video_format_copy(&dev->output.format, fmt);
  
  
  dev->vsink_priv = gavl_video_sink_create(get_func, put_func, dev, fmt);
  
  return 1;
  
  fail:
  return 0;
  }
#endif

static gavl_source_status_t get_frame_capture(void * priv, gavl_video_frame_t ** frame)
  {
  
  return GAVL_SOURCE_OK;
  }

static int init_video_capture(gavl_v4l2_device_t * dev, gavl_video_format_t * fmt, int num_bufs)
  {

  if(!(dev->capture.num_bufs = request_buffers_mmap(&dev->capture, num_bufs)))
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "Requesting capture buffers failed");
    goto fail;
    }
  
  stream_on(dev, dev->capture.buf_type);

  fmt->hwctx = dev->capture.ctx;
  
  dev->vsrc_priv = gavl_video_source_create(get_frame_capture, dev, GAVL_SOURCE_SRC_ALLOC, fmt);
  
  return 1;
  fail:
  return 0;
  
  }

#if 1
int gavl_v4l2_device_init_output(gavl_v4l2_device_t * dev,
                                 gavl_video_format_t * fmt)
  {
  int caps = 0;
  
  if(gavl_dictionary_get_int(&dev->dev, GAVL_V4L2_CAPABILITIES, &caps) &&
     (caps & V4L2_CAP_VIDEO_OUTPUT_MPLANE))
    dev->output.buf_type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
  else
    dev->output.buf_type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
  
  if(!init_video_output(dev, fmt, 2))
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "Cannot open V4L video output: Input format not supported");
    return 0;
    }

  init_output_context(dev);
  
  return 1;
  }
#endif

int gavl_v4l2_device_init_converter(gavl_v4l2_device_t * dev,
                                    gavl_video_format_t * src_fmt,
                                    gavl_video_format_t * dst_fmt)
  {
  int caps = 0;

  if(gavl_dictionary_get_int(&dev->dev, GAVL_V4L2_CAPABILITIES, &caps) &&
     (caps & V4L2_CAP_VIDEO_M2M_MPLANE))
    {
    dev->output.buf_type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    dev->capture.buf_type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    }
  else
    {
    dev->output.buf_type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    dev->capture.buf_type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    }

  if(!init_video_output(dev, src_fmt, 1))
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "Cannot open V4L video converter: Input format not supported");
    return 0;
    }

  if(!stream_on(dev, dev->output.buf_type))
    return 0;
  
  format_gavl_to_v4l2(src_fmt, &dev->capture.fmt, dev->capture.buf_type);

  if(my_ioctl(dev->fd, VIDIOC_S_FMT, &dev->capture.fmt) == -1)
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "VIDIOC_S_FMT failed: %s", strerror(errno));
    return 0;
    }
  
  if(!init_video_capture(dev, dst_fmt, 1))
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "Cannot open V4L video converter: Output format not supported");
    return 0;
    }
  
  //  pix_fmt_src = gavl_v4l2_pixelformat_to_pix_fmt(src_fmt->pixelformat);
  //  pix_fmt_dst = gavl_v4l2_pixelformat_to_pix_fmt(dst_fmt->pixelformat);
  
#if 0
  if(!pix_fmt_dst)
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "Cannot open V4L video converter: Output format not supported");
    return 0;
    }
#endif

  init_capture_context(dev);
  init_output_context(dev);
  
  return 0;
  }
  
int gavl_v4l2_device_get_fd(gavl_v4l2_device_t * dev)
  {
  return dev->fd;
  }

void gavl_v4l2_device_close(gavl_v4l2_device_t * dev)
  {
  if(dev->flags & CAPTURE_STREAM_ON)
    stream_off(dev, dev->capture.buf_type);
  if(dev->flags & OUTPUT_STREAM_ON)
    stream_off(dev, dev->output.buf_type);
  
#if 0  
  if(dev->hwctx_dmabuf)
    release_buffers_dmabuf(&dev->output, dev->output.num_bufs);
  else
#endif
    {
    if(dev->output.num_bufs)
      release_buffers_mmap(dev, dev->output.buf_type, dev->output.num_bufs);
    }

  if(dev->capture.num_bufs)
    release_buffers_mmap(dev, dev->capture.buf_type, dev->capture.num_bufs);
  
  gavl_dictionary_free(&dev->dev);
  gavl_dictionary_free(&dev->url_vars);
  gavl_array_free(&dev->buffer_formats);
  
#if 0  
  if(dev->hwctx_dmabuf)
    gavl_hw_ctx_destroy(dev->hwctx_dmabuf);
#endif
  
  if(dev->fd >= 0)
    close(dev->fd);
  
  if(dev->timer)
    gavl_timer_destroy(dev->timer);

  if(dev->sink_pixelformats)
    free(dev->sink_pixelformats);
  
  free_controls(dev);

  if(dev->cache)
    gavl_packet_pts_cache_destroy(dev->cache);

  if(dev->vsrc_priv)
    gavl_video_source_destroy(dev->vsrc_priv);

#ifdef COUNT_FRAMES
  gavl_log(GAVL_LOG_INFO, LOG_DOMAIN, "V4L2 output frame count: %"PRId64"\n",
           dev->output.frame_counter);
  
  gavl_log(GAVL_LOG_INFO, LOG_DOMAIN, "V4L2 capture frame count: %"PRId64"\n",
           dev->capture.frame_counter);
#endif
  
  port_cleanup(&dev->capture);
  port_cleanup(&dev->output);
  
  free(dev);
  }


gavl_video_source_t * gavl_v4l2_device_get_video_source(gavl_v4l2_device_t * dev)
  {
  return dev->vsrc_priv;
  }


gavl_video_sink_t * gavl_v4l2_device_get_video_sink(gavl_v4l2_device_t * dev)
  {
  return dev->vsink_priv;
  }

gavl_packet_source_t * gavl_v4l2_device_get_packet_source(gavl_v4l2_device_t * dev)
  {
  return dev->psrc_priv;
  }


int gavl_v4l2_get_device_info(const char * path, gavl_dictionary_t * dev)
  {
  gavl_v4l2_device_type_t type = GAVL_V4L2_DEVICE_UNKNOWN;
  struct v4l2_capability cap;
  gavl_array_t * src_formats;
  gavl_array_t * sink_formats;
  int fd;
  
  memset(&cap, 0, sizeof(cap));
  
  src_formats = NULL;
  sink_formats = NULL;
    
  if((fd = open(path, O_RDWR /* required */ | O_NONBLOCK, 0)) < 0)
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "Opening %s failed: %s",
             path, strerror(errno));
    return 0;
    }

  //  query_controls(fd);
  
  if(my_ioctl(fd, VIDIOC_QUERYCAP, &cap) == -1)
    {
    gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "Getting capabilities for %s failed: %s",
             path, strerror(errno));
    close(fd);
    return 0;
    } 
    

  //    fprintf(stderr, "Card:\n");
  //    gavl_hexdump(cap->card, 32, 16);
    
  //    fprintf(stderr, "Blupp 1 %s\n", (const char*)cap->card);
    
  gavl_dictionary_set_string(dev, GAVL_META_LABEL, (const char*)cap.card);
  gavl_dictionary_set_string(dev, GAVL_V4L2_DRIVER, (const char*)cap.driver);

  //    fprintf(stderr, "Blupp 2 %s\n", g.gl_pathv[i]);

  //    fprintf(stderr, "Blupp 3 %s\n", tmp_string);
    
  gavl_dictionary_set_string(dev, GAVL_META_URI, path);

  //    fprintf(stderr, "Blupp 4\n");
    
  gavl_dictionary_set_int(dev, GAVL_V4L2_CAPABILITIES, cap.capabilities);

  //    fprintf(stderr, "Blupp 5\n");
    
  /* Get source formats */
  if(cap.capabilities & (V4L2_CAP_VIDEO_CAPTURE_MPLANE | V4L2_CAP_VIDEO_M2M_MPLANE))
    {
    src_formats = gavl_dictionary_get_array_create(dev, GAVL_V4L2_SRC_FORMATS);
    query_formats(fd, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, src_formats);
    }
  else if(cap.capabilities & (V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_VIDEO_M2M))
    {
    src_formats = gavl_dictionary_get_array_create(dev, GAVL_V4L2_SRC_FORMATS);
    query_formats(fd, V4L2_BUF_TYPE_VIDEO_CAPTURE, src_formats);
    }

  if(!strcmp((char*)cap.driver, "v4l2 loopback"))
    type = GAVL_V4L2_DEVICE_LOOPBACK;
  
  /* Get output formats */
  if(cap.capabilities & (V4L2_CAP_VIDEO_OUTPUT_MPLANE | V4L2_CAP_VIDEO_M2M_MPLANE))
    {
    sink_formats = gavl_dictionary_get_array_create(dev, GAVL_V4L2_SINK_FORMATS);
    query_formats(fd, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, sink_formats);
    }
  else if(cap.capabilities & (V4L2_CAP_VIDEO_OUTPUT | V4L2_CAP_VIDEO_M2M))
    {
    sink_formats = gavl_dictionary_get_array_create(dev, GAVL_V4L2_SINK_FORMATS);
    query_formats(fd, V4L2_BUF_TYPE_VIDEO_OUTPUT, sink_formats);
    }

  if(src_formats && !src_formats->num_entries)
    {
    gavl_dictionary_set(dev, GAVL_V4L2_SRC_FORMATS, NULL);
    src_formats = NULL;
    }

  if(sink_formats && !sink_formats->num_entries)
    {
    gavl_dictionary_set(dev, GAVL_V4L2_SINK_FORMATS, NULL);
    sink_formats = NULL;
    }

  if(type == GAVL_V4L2_DEVICE_UNKNOWN)
    {
    if(src_formats && !sink_formats)
      {
      type = GAVL_V4L2_DEVICE_SOURCE;
      
      }
    else if(!src_formats && sink_formats)
      {
      type = GAVL_V4L2_DEVICE_SINK;
      
      }
    else if(src_formats && sink_formats)
      {
      int src_compressed;
      int sink_compressed;
      
      src_compressed = formats_compressed(src_formats);
      sink_compressed = formats_compressed(sink_formats);

      if(!src_compressed && sink_compressed)
        type = GAVL_V4L2_DEVICE_DECODER;
      else if(src_compressed && !sink_compressed)
        type = GAVL_V4L2_DEVICE_ENCODER;
      else if(!src_compressed && !sink_compressed)
        type = GAVL_V4L2_DEVICE_CONVERTER;
      else
        type = GAVL_V4L2_DEVICE_UNKNOWN;
      }
    else
      type = GAVL_V4L2_DEVICE_UNKNOWN;
    }

  //  fprintf(stderr, "Got type: %d (%08x)\n", type, type);
  
  gavl_dictionary_set_int(dev, GAVL_V4L2_TYPE, type);
  gavl_dictionary_set_string(dev, GAVL_V4L2_TYPE_STRING, get_type_label(type));

  /* Query controls */

  //  query_controls(fd, NULL);
  
  close(fd);
  
  return 1;
  }

void gavl_v4l2_devices_scan_by_type(int type_mask, gavl_array_t * ret)
  {
  int i;
  glob_t g;
  int type;
  
  memset(&g, 0, sizeof(g));
  
  glob("/dev/video*", 0, NULL, &g);

  for(i = 0; i < g.gl_pathc; i++)
    {
    gavl_value_t dev_val;
    gavl_dictionary_t * dev;
    
    gavl_value_init(&dev_val);
    dev = gavl_value_set_dictionary(&dev_val);
    gavl_v4l2_get_device_info(g.gl_pathv[i], dev);

    gavl_dictionary_get_int(dev, GAVL_V4L2_TYPE, &type);
    
    if(type_mask && !(type & type_mask))
      gavl_value_free(&dev_val);
    else
      gavl_array_splice_val_nocopy(ret, -1, 0, &dev_val);
    }

  globfree(&g);
  }

const gavl_dictionary_t * gavl_v4l2_get_decoder(const gavl_array_t * arr, gavl_codec_id_t id, const gavl_dictionary_t * stream)
  {
  int i, j;
  const gavl_array_t * formats;

  const gavl_dictionary_t * dev;
  const gavl_dictionary_t * fmt;
    
  int type = GAVL_V4L2_DEVICE_UNKNOWN;
  int codec_id;

  if(stream)
    {
    gavl_compression_info_t ci;
    gavl_compression_info_init(&ci);
    gavl_stream_get_compression_info(stream, &ci);
    id = ci.id;
    gavl_compression_info_free(&ci);
    }
  
  for(i = 0; i < arr->num_entries; i++)
    {
    if((dev = gavl_value_get_dictionary(&arr->entries[i])) &&
       gavl_dictionary_get_int(dev, GAVL_V4L2_TYPE, &type) &&
       (type == GAVL_V4L2_DEVICE_DECODER) &&
       (formats = gavl_dictionary_get_array(dev, GAVL_V4L2_SINK_FORMATS)))
      {
      for(j = 0; j < formats->num_entries; j++)
        {
        if((fmt = gavl_value_get_dictionary(&formats->entries[j])) &&
           gavl_dictionary_get_int(fmt, GAVL_V4L2_FORMAT_GAVL_CODEC_ID, &codec_id) &&
           (codec_id == id))
          {
          if(!stream || check_compat(dev, stream, GAVL_CODEC_ID_NONE))
            return dev;
          }
        }
      }
    }
  
  return NULL;
  }


void gavl_v4l2_devices_scan(gavl_array_t * ret)
  {
  return gavl_v4l2_devices_scan_by_type(0, ret);
  }

  
/* v4l formats vs gavl_pixelformat_t and 
   gavl_compression_id_t */

static const struct
  {
  uint32_t           v4l2;
  gavl_pixelformat_t pixelformat;
  gavl_codec_id_t codec_id;
  uint32_t           drm;
  //  int shuffle_indices[GAVL_MAX_COLOR_CHANNELS];
  }
pixelformats[] =
  {
    /*      Pixel format         FOURCC                        depth  Description  */
    // #define V4L2_PIX_FMT_RGB332  v4l2_fourcc('R','G','B','1') /*  8  RGB-3-3-2     */
    // #define V4L2_PIX_FMT_RGB444  v4l2_fourcc('R','4','4','4') /* 16  xxxxrrrr ggggbbbb */
    // #define V4L2_PIX_FMT_RGB555  v4l2_fourcc('R','G','B','O') /* 16  RGB-5-5-5     */
    // #define V4L2_PIX_FMT_RGB565  v4l2_fourcc('R','G','B','P') /* 16  RGB-5-6-5     */
    // #define V4L2_PIX_FMT_RGB555X v4l2_fourcc('R','G','B','Q') /* 16  RGB-5-5-5 BE  */
    // #define V4L2_PIX_FMT_RGB565X v4l2_fourcc('R','G','B','R') /* 16  RGB-5-6-5 BE  */

    // #define V4L2_PIX_FMT_BGR24   v4l2_fourcc('B','G','R','3') /* 24  BGR-8-8-8     */
    { V4L2_PIX_FMT_BGR24, GAVL_BGR_24, GAVL_CODEC_ID_NONE, DRM_FORMAT_BGR888 },
    // #define V4L2_PIX_FMT_RGB24   v4l2_fourcc('R','G','B','3') /* 24  RGB-8-8-8     */
    { V4L2_PIX_FMT_RGB24, GAVL_RGB_24, GAVL_CODEC_ID_NONE, DRM_FORMAT_RGB888 },
    //#define V4L2_PIX_FMT_RGBA32  v4l2_fourcc('A', 'B', '2', '4') /* 32  RGBA-8-8-8-8  */
    { V4L2_PIX_FMT_RGBA32, GAVL_RGBA_32, GAVL_CODEC_ID_NONE, DRM_FORMAT_ABGR8888 },
    // #define V4L2_PIX_FMT_GREY    v4l2_fourcc('G','R','E','Y') /*  8  Greyscale     */
    { V4L2_PIX_FMT_GREY, GAVL_GRAY_8, GAVL_CODEC_ID_NONE, 0 },
    //#define V4L2_PIX_FMT_RGBX32  v4l2_fourcc('X', 'B', '2', '4') /* 32  RGBX-8-8-8-8  */
    { V4L2_PIX_FMT_RGBX32, GAVL_RGB_32, GAVL_CODEC_ID_NONE, DRM_FORMAT_XBGR8888 },
    // #define V4L2_PIX_FMT_BGR32   v4l2_fourcc('B','G','R','4') /* 32  BGR-8-8-8-8   */
    { V4L2_PIX_FMT_BGR32, GAVL_BGR_32, GAVL_CODEC_ID_NONE, DRM_FORMAT_BGRX8888 },
    // #define V4L2_PIX_FMT_RGB32   v4l2_fourcc('R','G','B','4') /* 32  RGB-8-8-8-8   */
    { V4L2_PIX_FMT_RGB32, GAVL_RGB_32, GAVL_CODEC_ID_NONE, DRM_FORMAT_RGBX8888 },

    //#define V4L2_PIX_FMT_XBGR32  v4l2_fourcc('X', 'R', '2', '4') /* 32  BGRX-8-8-8-8  */
    { V4L2_PIX_FMT_XBGR32, GAVL_BGR_32, GAVL_CODEC_ID_NONE, DRM_FORMAT_XRGB8888 },
    
#if 1

    //#define V4L2_PIX_FMT_BGRX32  v4l2_fourcc('R', 'X', '2', '4') /* 32  XBGR-8-8-8-8  */
    { V4L2_PIX_FMT_BGRX32, GAVL_PIXELFORMAT_EXTENDED, GAVL_CODEC_ID_NONE, DRM_FORMAT_RGBX8888 },

    
    //#define V4L2_PIX_FMT_ABGR32  v4l2_fourcc('A', 'R', '2', '4') /* 32  BGRA-8-8-8-8  */
    { V4L2_PIX_FMT_ABGR32, GAVL_PIXELFORMAT_EXTENDED, GAVL_CODEC_ID_NONE, DRM_FORMAT_ARGB8888 },


    //#define V4L2_PIX_FMT_BGRA32  v4l2_fourcc('R', 'A', '2', '4') /* 32  ABGR-8-8-8-8  */
    { V4L2_PIX_FMT_BGRA32, GAVL_PIXELFORMAT_EXTENDED, GAVL_CODEC_ID_NONE, DRM_FORMAT_RGBA8888 },

    //#define V4L2_PIX_FMT_ARGB32  v4l2_fourcc('B', 'A', '2', '4') /* 32  ARGB-8-8-8-8  */
    { V4L2_PIX_FMT_ARGB32, GAVL_PIXELFORMAT_EXTENDED, GAVL_CODEC_ID_NONE, DRM_FORMAT_BGRA8888 },

    //#define V4L2_PIX_FMT_XRGB32  v4l2_fourcc('B', 'X', '2', '4') /* 32  XRGB-8-8-8-8  */
    { V4L2_PIX_FMT_XRGB32, GAVL_PIXELFORMAT_EXTENDED, GAVL_CODEC_ID_NONE, DRM_FORMAT_BGRX8888 },
    
#endif

    { V4L2_PIX_FMT_GREY, GAVL_GRAY_8,  GAVL_CODEC_ID_NONE, DRM_FORMAT_R8 },

    // #define V4L2_PIX_FMT_PAL8    v4l2_fourcc('P','A','L','8') /*  8  8-bit palette */
    // #define V4L2_PIX_FMT_YVU410  v4l2_fourcc('Y','V','U','9') /*  9  YVU 4:1:0     */
#ifdef DRM_FORMAT_YVU410
    { V4L2_PIX_FMT_YVU410, GAVL_YUV_410_P, GAVL_CODEC_ID_NONE, DRM_FORMAT_YVU410 },
#endif
    // #define V4L2_PIX_FMT_YVU420  v4l2_fourcc('Y','V','1','2') /* 12  YVU 4:2:0     */
#ifdef DRM_FORMAT_YVU420
    { V4L2_PIX_FMT_YVU420, GAVL_YUV_420_P, GAVL_CODEC_ID_NONE, DRM_FORMAT_YVU420 },
    { V4L2_PIX_FMT_YVU420M, GAVL_YUV_420_P, GAVL_CODEC_ID_NONE, DRM_FORMAT_YVU420 },
#endif
    // #define V4L2_PIX_FMT_YUYV    v4l2_fourcc('Y','U','Y','V') /* 16  YUV 4:2:2     */
    { V4L2_PIX_FMT_YUYV, GAVL_YUY2, GAVL_CODEC_ID_NONE, DRM_FORMAT_YUYV },
    // #define V4L2_PIX_FMT_UYVY    v4l2_fourcc('U','Y','V','Y') /* 16  YUV 4:2:2     */
    { V4L2_PIX_FMT_UYVY, GAVL_UYVY, GAVL_CODEC_ID_NONE, DRM_FORMAT_UYVY },
    // #define V4L2_PIX_FMT_YUV422P v4l2_fourcc('4','2','2','P') /* 16  YVU422 planar */
    { V4L2_PIX_FMT_YUV422P, GAVL_YUV_422_P, GAVL_CODEC_ID_NONE,  DRM_FORMAT_YUV422 },
    { V4L2_PIX_FMT_YUV422P, GAVL_YUVJ_422_P, GAVL_CODEC_ID_NONE,  DRM_FORMAT_YUV422},
    // #define V4L2_PIX_FMT_YUV411P v4l2_fourcc('4','1','1','P') /* 16  YVU411 planar */
#ifdef DRM_FORMAT_YUV411
    { V4L2_PIX_FMT_YUV411P, GAVL_YUV_411_P, GAVL_CODEC_ID_NONE, DRM_FORMAT_YUV411 },
#endif
    // #define V4L2_PIX_FMT_Y41P    v4l2_fourcc('Y','4','1','P') /* 12  YUV 4:1:1 (packed) */
    // #define V4L2_PIX_FMT_YUV444  v4l2_fourcc('Y','4','4','4') /* 16  xxxxyyyy uuuuvvvv */
    // #define V4L2_PIX_FMT_YUV555  v4l2_fourcc('Y','U','V','O') /* 16  YUV-5-5-5     */
    // #define V4L2_PIX_FMT_YUV565  v4l2_fourcc('Y','U','V','P') /* 16  YUV-5-6-5     */
    // #define V4L2_PIX_FMT_YUV32   v4l2_fourcc('Y','U','V','4') /* 32  YUV-8-8-8-8   */

/* two planes -- one Y, one Cr + Cb interleaved  */
    // #define V4L2_PIX_FMT_NV12    v4l2_fourcc('N','V','1','2') /* 12  Y/CbCr 4:2:0  */
    // #define V4L2_PIX_FMT_NV21    v4l2_fourcc('N','V','2','1') /* 12  Y/CrCb 4:2:0  */

/*  The following formats are not defined in the V4L2 specification */
    // #define V4L2_PIX_FMT_YUV410  v4l2_fourcc('Y','U','V','9') /*  9  YUV 4:1:0     */
    // #define V4L2_PIX_FMT_YUV420  v4l2_fourcc('Y','U','1','2') /* 12  YUV 4:2:0     */
   { V4L2_PIX_FMT_YUV420, GAVL_YUV_420_P, GAVL_CODEC_ID_NONE, DRM_FORMAT_YUV420  },
   { V4L2_PIX_FMT_YUV420, GAVL_YUVJ_420_P, GAVL_CODEC_ID_NONE, DRM_FORMAT_YUV420 },
   { V4L2_PIX_FMT_YUV420M, GAVL_YUV_420_P, GAVL_CODEC_ID_NONE, DRM_FORMAT_YUV420  },
   { V4L2_PIX_FMT_YUV420M, GAVL_YUVJ_420_P, GAVL_CODEC_ID_NONE, DRM_FORMAT_YUV420 },
   
    // #define V4L2_PIX_FMT_YYUV    v4l2_fourcc('Y','Y','U','V') /* 16  YUV 4:2:2     */
    // #define V4L2_PIX_FMT_HI240   v4l2_fourcc('H','I','2','4') /*  8  8-bit color   */
    // #define V4L2_PIX_FMT_HM12    v4l2_fourcc('H','M','1','2') /*  8  YUV 4:2:0 16x16 macroblocks */

/* see http://www.siliconimaging.com/RGB%20Bayer.htm */
    // #define V4L2_PIX_FMT_SBGGR8  v4l2_fourcc('B','A','8','1') /*  8  BGBG.. GRGR.. */

/* compressed formats */

/* compressed formats */
// #define V4L2_PIX_FMT_MJPEG    v4l2_fourcc('M', 'J', 'P', 'G') /* Motion-JPEG   */

    
// #define V4L2_PIX_FMT_JPEG     v4l2_fourcc('J', 'P', 'E', 'G') /* JFIF JPEG     */
   { V4L2_PIX_FMT_JPEG, GAVL_PIXELFORMAT_NONE, GAVL_CODEC_ID_JPEG },
   { V4L2_PIX_FMT_MJPEG, GAVL_PIXELFORMAT_NONE, GAVL_CODEC_ID_JPEG },
   
// #define V4L2_PIX_FMT_DV       v4l2_fourcc('d', 'v', 's', 'd') /* 1394          */

   // #define V4L2_PIX_FMT_MPEG     v4l2_fourcc('M', 'P', 'E', 'G') /* MPEG-1/2/4 Multiplexed */
    // #define V4L2_PIX_FMT_H264     v4l2_fourcc('H', '2', '6', '4') /* H264 with start codes */
   { V4L2_PIX_FMT_H264, GAVL_PIXELFORMAT_NONE, GAVL_CODEC_ID_H264 },
    // #define V4L2_PIX_FMT_H264_NO_SC v4l2_fourcc('A', 'V', 'C', '1') /* H264 without start codes */
    // #define V4L2_PIX_FMT_H264_MVC v4l2_fourcc('M', '2', '6', '4') /* H264 MVC */
    // #define V4L2_PIX_FMT_H263     v4l2_fourcc('H', '2', '6', '3') /* H263          */
    // #define V4L2_PIX_FMT_MPEG1    v4l2_fourcc('M', 'P', 'G', '1') /* MPEG-1 ES     */
   { V4L2_PIX_FMT_MPEG1, GAVL_PIXELFORMAT_NONE, GAVL_CODEC_ID_MPEG1 },
    // #define V4L2_PIX_FMT_MPEG2    v4l2_fourcc('M', 'P', 'G', '2') /* MPEG-2 ES     */
   { V4L2_PIX_FMT_MPEG2, GAVL_PIXELFORMAT_NONE, GAVL_CODEC_ID_MPEG2 },
    // #define V4L2_PIX_FMT_MPEG2_SLICE v4l2_fourcc('M', 'G', '2', 'S') /* MPEG-2 parsed slice data */
    // #define V4L2_PIX_FMT_MPEG4    v4l2_fourcc('M', 'P', 'G', '4') /* MPEG-4 part 2 ES */
   { V4L2_PIX_FMT_MPEG4, GAVL_PIXELFORMAT_NONE, GAVL_CODEC_ID_MPEG4_ASP },
    // #define V4L2_PIX_FMT_XVID     v4l2_fourcc('X', 'V', 'I', 'D') /* Xvid           */
    // #define V4L2_PIX_FMT_VC1_ANNEX_G v4l2_fourcc('V', 'C', '1', 'G') /* SMPTE 421M Annex G compliant stream */
    // #define V4L2_PIX_FMT_VC1_ANNEX_L v4l2_fourcc('V', 'C', '1', 'L') /* SMPTE 421M Annex L compliant stream */
    // #define V4L2_PIX_FMT_VP8      v4l2_fourcc('V', 'P', '8', '0') /* VP8 */
   { V4L2_PIX_FMT_VP8, GAVL_PIXELFORMAT_NONE, GAVL_CODEC_ID_VP8 },
    // #define V4L2_PIX_FMT_VP9      v4l2_fourcc('V', 'P', '9', '0') /* VP9 */
   { V4L2_PIX_FMT_HEVC, GAVL_PIXELFORMAT_NONE, GAVL_CODEC_ID_H265 }, /* HEVC aka H.265 */
    // #define V4L2_PIX_FMT_FWHT     v4l2_fourcc('F', 'W', 'H', 'T') /* Fast Walsh Hadamard Transform (vicodec) */
    // #define V4L2_PIX_FMT_FWHT_STATELESS     v4l2_fourcc('S', 'F', 'W', 'H') /* Stateless FWHT (vicodec) */
    
/*  Vendor-specific formats   */
    // #define V4L2_PIX_FMT_WNVA     v4l2_fourcc('W','N','V','A') /* Winnov hw compress */
    // #define V4L2_PIX_FMT_SN9C10X  v4l2_fourcc('S','9','1','0') /* SN9C10x compression */
    // #define V4L2_PIX_FMT_PWC1     v4l2_fourcc('P','W','C','1') /* pwc older webcam */
    // #define V4L2_PIX_FMT_PWC2     v4l2_fourcc('P','W','C','2') /* pwc newer webcam */
    // #define V4L2_PIX_FMT_ET61X251 v4l2_fourcc('E','6','2','5') /* ET61X251 compression */
   
   { },
  };

gavl_codec_id_t gavl_v4l2_pix_fmt_to_codec_id(uint32_t fmt)
  {
  int idx = 0;

  while(pixelformats[idx].v4l2)
    {
    if(pixelformats[idx].v4l2 == fmt)
      return pixelformats[idx].codec_id;
    idx++;
    }

  if(gavl_v4l2_pix_fmt_to_pixelformat(fmt, V4L2_QUANTIZATION_DEFAULT) == GAVL_PIXELFORMAT_NONE)
    return GAVL_CODEC_ID_EXTENDED;
  
  return GAVL_CODEC_ID_NONE;
  }

uint32_t gavl_v4l2_codec_id_to_pix_fmt(gavl_codec_id_t id)
  {
  int idx = 0;

  while(pixelformats[idx].v4l2)
    {
    if(pixelformats[idx].codec_id == id)
      return pixelformats[idx].v4l2;
    idx++;
    }
  return 0;
  }

uint32_t gavl_v4l2_pix_fmt_to_drm_fourcc(uint32_t fmt)
  {
  int idx = 0;
  
  while(pixelformats[idx].v4l2)
    {
    if(pixelformats[idx].v4l2 == fmt)
      return pixelformats[idx].drm;
    idx++;
    }
  return 0;
  }

gavl_pixelformat_t gavl_v4l2_pix_fmt_to_pixelformat(uint32_t fmt, int quantization)
  {
  int idx = 0;
  
  while(pixelformats[idx].v4l2)
    {
    if(pixelformats[idx].v4l2 == fmt)
      {
      if(quantization == V4L2_QUANTIZATION_FULL_RANGE)
        {
        if(pixelformats[idx].v4l2 == V4L2_PIX_FMT_YVU420)
          return GAVL_YUVJ_420_P;
        if(pixelformats[idx].v4l2 == V4L2_PIX_FMT_YUV422P)
          return GAVL_YUVJ_422_P;
        if(pixelformats[idx].v4l2 == V4L2_PIX_FMT_YUV444M)
          return GAVL_YUVJ_444_P;
        }
      
      return pixelformats[idx].pixelformat;
      }
    idx++;
    }
  return GAVL_PIXELFORMAT_NONE;
  }

uint32_t gavl_v4l2_pixelformat_to_pix_fmt(gavl_pixelformat_t fmt, int * quantization)
  {
  int idx = 0;

  while(pixelformats[idx].v4l2)
    {
    if(pixelformats[idx].pixelformat == fmt)
      {
      if(gavl_pixelformat_is_yuv(fmt) &&
         gavl_pixelformat_is_jpeg_scaled(fmt))
        *quantization = V4L2_QUANTIZATION_FULL_RANGE;
      else
        *quantization = V4L2_QUANTIZATION_DEFAULT;
      
      return pixelformats[idx].v4l2;
      }
    idx++;
    }
  return 0;
  }

static void format_v4l2_to_gavl(const struct v4l2_format * v4l,
                                const struct v4l2_streamparm * parm,
                                gavl_video_format_t * gavl, int type)
  {
  if(IS_PLANAR(type))
    {
    gavl->image_width = v4l->fmt.pix_mp.width;
    gavl->image_height = v4l->fmt.pix_mp.height;
    gavl->pixelformat = gavl_v4l2_pix_fmt_to_pixelformat(v4l->fmt.pix_mp.pixelformat, v4l->fmt.pix_mp.quantization);
    }
  else
    {
    gavl->image_width = v4l->fmt.pix.width;
    gavl->image_height = v4l->fmt.pix.height;
    gavl->pixelformat = gavl_v4l2_pix_fmt_to_pixelformat(v4l->fmt.pix.pixelformat, v4l->fmt.pix.quantization);
    }
  gavl->pixel_width = 1;
  gavl->pixel_height = 1;
  gavl->frame_width = gavl->image_width;
  gavl->frame_height = gavl->image_height;
  gavl->framerate_mode = GAVL_FRAMERATE_VARIABLE;
  gavl->timescale      = GAVL_TIME_SCALE;

#if 0
  
  if(IS_CAPTURE(type) && parm)
    {
#if 0
    if(parm->parm.capture.capability & V4L2_CAP_TIMEPERFRAME)
      {
      gavl->framerate_mode = GAVL_FRAMERATE_CONSTANT;
      gavl->timescale      = parm->parm.capture.timeperframe.denominator;
      gavl->frame_duration = parm->parm.capture.timeperframe.numerator;
      }
    else
      {
#endif
      gavl->framerate_mode = GAVL_FRAMERATE_VARIABLE;
      gavl->timescale      = GAVL_TIME_SCALE;
#if 0
      }
#endif
    }
#endif

  }


static void format_gavl_to_v4l2(const gavl_video_format_t * gavl,
                                struct v4l2_format * v4l, int type)
  {
  int quantization = 0;

  memset(v4l, 0, sizeof(*v4l));

  v4l->type = type;
  
  if(IS_PLANAR(type))
    {
    v4l->fmt.pix_mp.width  = gavl->image_width;
    v4l->fmt.pix_mp.height = gavl->image_height;
    v4l->fmt.pix_mp.field = V4L2_FIELD_ANY;
    
    v4l->fmt.pix_mp.pixelformat = gavl_v4l2_pixelformat_to_pix_fmt(gavl->pixelformat,
                                                                   &quantization);
    v4l->fmt.pix_mp.quantization = quantization;
    
    }
  else
    {
    v4l->fmt.pix.width  = gavl->image_width;
    v4l->fmt.pix.height = gavl->image_height;
    v4l->fmt.pix_mp.field = V4L2_FIELD_ANY;
    
    v4l->fmt.pix.pixelformat = gavl_v4l2_pixelformat_to_pix_fmt(gavl->pixelformat,
                                                                &quantization);
    v4l->fmt.pix.quantization = quantization;
    }
  
  }

static int export_video_frame_v4l2(const gavl_video_format_t * vfmt, gavl_video_frame_t * src, gavl_video_frame_t * dst)
  {
  gavl_hw_type_t dst_hw_type = gavl_hw_ctx_get_type(dst->hwctx);

  switch(dst_hw_type)
    {
#ifdef HAVE_DRM
    case GAVL_HW_DMABUFFER:
      {
      int i;
      port_t * port = src->storage;
      uint32_t fmt = 0;
      gavl_dmabuf_video_frame_t * dma_frame = dst->storage;
      gavl_v4l2_device_t * dev;
      
      dev = port->dev;
      
      if(IS_CAPTURE(port->buf_type))
        port = &dev->capture;
      else
        port = &dev->output;
      
      if(IS_PLANAR(port->buf_type))
        {
        dma_frame->num_buffers = port->bufs[src->buf_idx].buf.length;
        for(i = 0; i < dma_frame->num_buffers; i++)
          {
          dma_frame->buffers[i].map_len = port->bufs[src->buf_idx].buf.m.planes[i].length;
          }
#if 0
        if(IS_PLANAR(dev->capture.buf_type))
          pixelformat = dev->capture.fmt.fmt.pix_mp.pixelformat;
        else
          pixelformat = dev->capture.fmt.fmt.pix.pixelformat;
#endif
        
        fmt = port->fmt.fmt.pix_mp.pixelformat;
        }
      else
        {
        dma_frame->num_buffers = 1;
        dma_frame->buffers[0].map_len = port->bufs[src->buf_idx].buf.length;
        fmt = port->fmt.fmt.pix.pixelformat;
        }
      
      
      dma_frame->frame_info.num_planes = gavl_pixelformat_num_planes(vfmt->pixelformat);
      
      dma_frame->frame_info.fourcc = gavl_v4l2_pix_fmt_to_drm_fourcc(fmt);
      
      /* Export buffers */
      for(i = 0; i < dma_frame->num_buffers; i++)
        {
        struct v4l2_exportbuffer expbuf;
    
        memset(&expbuf, 0, sizeof(expbuf));
        expbuf.type = port->buf_type;
        expbuf.index = src->buf_idx;
        expbuf.plane = i;
    
        if(my_ioctl(dev->fd, VIDIOC_EXPBUF, &expbuf) == -1)
          {
          gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "Exporting buffer failed: %s", strerror(errno));
          return 0;
          }
        dma_frame->buffers[i].fd = expbuf.fd;
        }
      
      /* Setup planes */
      for(i = 0; i < dma_frame->frame_info.num_planes; i++)
        {
        dst->strides[i] = src->strides[i];
        dma_frame->frame_info.planes[i].stride = src->strides[i];
        
        if(!i)
          {
          dma_frame->frame_info.planes[i].buf_idx = 0;
          dma_frame->frame_info.planes[i].offset = 0;
          }
        else if(dma_frame->num_buffers == 1)
          {
          dma_frame->frame_info.planes[i].buf_idx = 0;
          dma_frame->frame_info.planes[i].offset = src->planes[i] - src->planes[0];
          }
        else
          {
          dma_frame->frame_info.planes[i].buf_idx = i;
          dma_frame->frame_info.planes[i].offset = 0;
          }
        }
      }
    return 1;
#endif
    default:
      break;
    }
  return 0;
  }

static const gavl_dictionary_t * can_export_v4l2(gavl_hw_context_t * ctx, const gavl_array_t * arr)
  {
  const gavl_dictionary_t * ret;
  int hw = 0;
  
  if(!arr || !arr->num_entries || !(ret = gavl_value_get_dictionary(&arr->entries[0])) ||
     !gavl_dictionary_get_int(ret, GAVL_HW_BUF_TYPE, &hw))
    return NULL;
  
  
  switch(hw)
    {
#ifdef HAVE_DRM
    case GAVL_HW_DMABUFFER:
      {
      /* Test if buffer exporting actually works */
      gavl_hw_context_t * dma_ctx = NULL;
      gavl_video_frame_t * dma_frame = NULL;
      port_t * port = ctx->native;
      gavl_v4l2_device_t * dev = port->dev;
      gavl_video_format_t fmt;
      gavl_video_frame_t * frame = gavl_video_frame_create(NULL);
      
      if(dev->flags & DMABUF_CHECKED)
        return ret;
      
      if(!port->num_bufs)
        {
        gavl_log(GAVL_LOG_ERROR, LOG_DOMAIN, "Cannot check DMABUF export support: No buffers allocated yet");
        return 0;
        }
      
      dev->flags |= DMABUF_CHECKED;
      
      if(port->bufs[0].buf.memory != V4L2_MEMORY_MMAP)
        {
        gavl_log(GAVL_LOG_INFO, LOG_DOMAIN, "DMABUF export not supported (no mmapped buffers)");
        return 0;
        }
      
      gavl_video_format_copy(&fmt, &port->format);
      
      dma_ctx = gavl_hw_ctx_create_dma();
      gavl_hw_ctx_set_video_importer(dma_ctx, ctx, &fmt);
      dma_frame = gavl_hw_video_frame_create(dma_ctx, 0);
      
      //     buffer_to_video_frame_mmap_internal(port);

      frame->buf_idx = 0;
      frame->hwctx = port->ctx;
      frame->storage = port;
      buffer_to_video_frame_mmap_internal(port, &port->bufs[0], frame);
      
      if(export_video_frame_v4l2(&port->format, frame, dma_frame))
        {
        gavl_dmabuf_video_frame_t * dma_storage = dma_frame->storage;

        if(!gavl_hw_buf_desc_supports_dma_fourcc(arr, dma_storage->frame_info.fourcc))
          {
          gavl_log(GAVL_LOG_WARNING, LOG_DOMAIN,
                   "DMABUF export supported but fourcc cannot be imported");
          ret = NULL;
          }
        else
          gavl_log(GAVL_LOG_INFO, LOG_DOMAIN,
                   "DMABUF export supported");
        }
      else
        {
        gavl_log(GAVL_LOG_WARNING, LOG_DOMAIN,
                 "DMABUF export not supported by driver");
        ret = NULL;
        }

      if(frame)
        {
        gavl_video_frame_null(frame);
        gavl_video_frame_destroy(frame);
        }
      
      if(dma_frame)
        gavl_video_frame_destroy(dma_frame);
      if(dma_ctx)
        gavl_hw_ctx_destroy(dma_ctx);
      
      if(ret)
        dev->flags |= DMABUF_SUPPORTED;
      return ret;
      }
      break;
#endif
    default:
      break;
    }
  return 0;
  }

/* hw context associated with a device */

gavl_hw_context_t * gavl_v4l2_device_get_output_context(gavl_v4l2_device_t * dev)
  {
  return dev->output.ctx;
  }

gavl_hw_context_t * gavl_v4l2_device_get_capture_context(gavl_v4l2_device_t * dev)
  {
  return dev->capture.ctx;
  }

void gavl_v4l2_device_set_buffer_formats(gavl_v4l2_device_t * dev, const gavl_array_t * arr)
  {
  gavl_array_reset(&dev->buffer_formats);
  gavl_array_copy(&dev->buffer_formats, arr);

  /* TODO */
  // gavl_hw_ctx_set_shared(dev->capture.ctx);
  }
