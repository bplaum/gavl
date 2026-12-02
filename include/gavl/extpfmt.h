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



#ifndef GAVL_EXTPFMT_H_INCLUDED
#define GAVL_EXTPFMT_H_INCLUDED

/* Extended pixelformats */

#include <gavl/compression.h>
#include <gavl/gavldsp.h>

#define GAVL_EPFMT_NV12 GAVL_MK_FOURCC('N', 'V', '1', '2')

/* Definitions from libavcodec/raw.c */
#define GAVL_EPFMT_AV_PIX_FMT_YUV420P9LE  GAVL_MK_FOURCC('Y', '3', 11 ,  9 )
#define GAVL_EPFMT_AV_PIX_FMT_YUV420P9BE  GAVL_MK_FOURCC( 9 , 11 , '3', 'Y')
#define GAVL_EPFMT_AV_PIX_FMT_YUV422P9LE  GAVL_MK_FOURCC('Y', '3', 10 ,  9 )
#define GAVL_EPFMT_AV_PIX_FMT_YUV422P9BE  GAVL_MK_FOURCC( 9 , 10 , '3', 'Y')
#define GAVL_EPFMT_AV_PIX_FMT_YUV444P9LE  GAVL_MK_FOURCC('Y', '3',  0 ,  9 )
#define GAVL_EPFMT_AV_PIX_FMT_YUV444P9BE  GAVL_MK_FOURCC( 9 ,  0 , '3', 'Y')
#define GAVL_EPFMT_AV_PIX_FMT_YUV420P10LE GAVL_MK_FOURCC('Y', '3', 11 , 10 )
#define GAVL_EPFMT_AV_PIX_FMT_YUV420P10BE GAVL_MK_FOURCC(10 , 11 , '3', 'Y')
#define GAVL_EPFMT_AV_PIX_FMT_YUV422P10LE GAVL_MK_FOURCC('Y', '3', 10 , 10 )
#define GAVL_EPFMT_AV_PIX_FMT_YUV422P10BE GAVL_MK_FOURCC(10 , 10 , '3', 'Y')
#define GAVL_EPFMT_AV_PIX_FMT_YUV444P10LE GAVL_MK_FOURCC('Y', '3',  0 , 10 )
#define GAVL_EPFMT_AV_PIX_FMT_YUV444P10BE GAVL_MK_FOURCC(10 ,  0 , '3', 'Y')
#define GAVL_EPFMT_AV_PIX_FMT_YUV420P12LE GAVL_MK_FOURCC('Y', '3', 11 , 12 )
#define GAVL_EPFMT_AV_PIX_FMT_YUV420P12BE GAVL_MK_FOURCC(12 , 11 , '3', 'Y')
#define GAVL_EPFMT_AV_PIX_FMT_YUV422P12LE GAVL_MK_FOURCC('Y', '3', 10 , 12 )
#define GAVL_EPFMT_AV_PIX_FMT_YUV422P12BE GAVL_MK_FOURCC(12 , 10 , '3', 'Y')
#define GAVL_EPFMT_AV_PIX_FMT_YUV444P12LE GAVL_MK_FOURCC('Y', '3',  0 , 12 )
#define GAVL_EPFMT_AV_PIX_FMT_YUV444P12BE GAVL_MK_FOURCC(12 ,  0 , '3', 'Y')
#define GAVL_EPFMT_AV_PIX_FMT_YUV420P14LE GAVL_MK_FOURCC('Y', '3', 11 , 14 )
#define GAVL_EPFMT_AV_PIX_FMT_YUV420P14BE GAVL_MK_FOURCC(14 , 11 , '3', 'Y')
#define GAVL_EPFMT_AV_PIX_FMT_YUV422P14LE GAVL_MK_FOURCC('Y', '3', 10 , 14 )
#define GAVL_EPFMT_AV_PIX_FMT_YUV422P14BE GAVL_MK_FOURCC(14 , 10 , '3', 'Y')
#define GAVL_EPFMT_AV_PIX_FMT_YUV444P14LE GAVL_MK_FOURCC('Y', '3',  0 , 14 )
#define GAVL_EPFMT_AV_PIX_FMT_YUV444P14BE GAVL_MK_FOURCC(14 ,  0 , '3', 'Y')
#define GAVL_EPFMT_AV_PIX_FMT_YUV420P16LE GAVL_MK_FOURCC('Y', '3', 11 , 16 )
#define GAVL_EPFMT_AV_PIX_FMT_YUV420P16BE GAVL_MK_FOURCC(16 , 11 , '3', 'Y')
#define GAVL_EPFMT_AV_PIX_FMT_YUV422P16LE GAVL_MK_FOURCC('Y', '3', 10 , 16 )
#define GAVL_EPFMT_AV_PIX_FMT_YUV422P16BE GAVL_MK_FOURCC(16 , 10 , '3', 'Y')
#define GAVL_EPFMT_AV_PIX_FMT_YUV444P16LE GAVL_MK_FOURCC('Y', '3',  0 , 16 )
#define GAVL_EPFMT_AV_PIX_FMT_YUV444P16BE GAVL_MK_FOURCC(16 ,  0 , '3', 'Y')

#define GAVL_EPFMT_AV_PIX_FMT_YUVA420P    GAVL_MK_FOURCC('Y', '4', 11 ,  8 )
#define GAVL_EPFMT_AV_PIX_FMT_YUVA422P    GAVL_MK_FOURCC('Y', '4', 10 ,  8 )
#define GAVL_EPFMT_AV_PIX_FMT_YUVA444P    GAVL_MK_FOURCC('Y', '4',  0 ,  8 )



typedef void (*gavl_video_import_ext_fmt)(const gavl_video_format_t * dst_format,
                                          const gavl_video_frame_t * src_frame,
                                          gavl_video_frame_t * dst_frame,
                                          gavl_dsp_context_t * dsp);

gavl_video_import_ext_fmt gavl_video_import_ext_fmt_init(const gavl_video_format_t * src_fmt,
                                                         gavl_video_format_t * dst_fmt);




#endif // GAVL_EXTPFMT_H_INCLUDED

