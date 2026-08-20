#include "VodHDRHelper.h"
#include <QDebug>

HDRParams detectHDR(const AVCodecContext* codecCtx, const AVCodecParameters* videoPar,
                    AVFormatContext* fmtCtx, int videoStreamIdx)
{
    HDRParams p;
    int colorspace = (videoPar->color_space != AVCOL_SPC_UNSPECIFIED) ? videoPar->color_space : codecCtx->colorspace;
    int color_trc  = (videoPar->color_trc != AVCOL_TRC_UNSPECIFIED)   ? videoPar->color_trc   : codecCtx->color_trc;
    int color_prim = (videoPar->color_primaries != AVCOL_PRI_UNSPECIFIED) ? videoPar->color_primaries : codecCtx->color_primaries;
    int color_range = (videoPar->color_range != AVCOL_RANGE_UNSPECIFIED)  ? videoPar->color_range : codecCtx->color_range;

    bool is709 = (colorspace == AVCOL_SPC_BT709 || colorspace == AVCOL_SPC_BT2020_NCL
               || colorspace == AVCOL_SPC_BT2020_CL || codecCtx->height >= 720);
    if (colorspace == AVCOL_SPC_BT470BG || colorspace == AVCOL_SPC_SMPTE170M)
        is709 = false;

    p.isHdr = (color_trc == AVCOL_TRC_SMPTE2084 || color_trc == AVCOL_TRC_ARIB_STD_B67);
    if (is709)
        p.shaderMat = {1.164f, 1.164f, 1.164f, 0.0f, -0.213f, 2.112f, 1.793f, -0.533f, 0.0f};
    else
        p.shaderMat = {1.164f, 1.164f, 1.164f, 0.0f, -0.392f, 2.017f, 1.596f, -0.813f, 0.0f};

    p.bright = p.isHdr ? 0.1f : 0.0f;
    p.contrast = p.isHdr ? 1.05f : 1.0f;

    // MaxCLL from side data
    AVCodecParameters* vp = fmtCtx->streams[videoStreamIdx]->codecpar;
    for (int i = 0; i < vp->nb_coded_side_data; i++) {
        if (vp->coded_side_data[i].type == AV_PKT_DATA_CONTENT_LIGHT_LEVEL
            && vp->coded_side_data[i].size >= 8) {
            uint16_t* cll = (uint16_t*)vp->coded_side_data[i].data;
            if (cll[0] > 0) p.maxCLL = (float)cll[0];
            break;
        }
    }

    qDebug() << "【源帧信息】pix_fmt:" << (int)codecCtx->pix_fmt
             << " colorspace:" << colorspace << " color_trc:" << color_trc
             << " color_primaries:" << color_prim << " color_range:" << color_range
             << " HDR:" << (p.isHdr ? "yes" : "no")
             << " coeff:" << (is709 ? "BT.709" : "BT.601");
    return p;
}
