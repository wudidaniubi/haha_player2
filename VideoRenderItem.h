#pragma once
#include "IVideoRenderer.h"
#include <QQuickFramebufferObject>
#include <mutex>
#include <vector>
#include <array>

// OpenGL 后端：QQuickFramebufferObject + YUV→RGB shader
class VideoRenderItem : public QQuickFramebufferObject, public IVideoRenderer
{
    Q_OBJECT
public:
    explicit VideoRenderItem(QQuickItem *parent = nullptr);
    ~VideoRenderItem() override = default;

    QQuickItem* item() override { return this; }

    Renderer *createRenderer() const override;

    VideoSubmitResult updateFrame(int width, int height,
        const uint8_t* yData, const uint8_t* uData, const uint8_t* vData,
        int yStride = 0, int uvStride = 0) override;
    VideoSubmitResult updateFrameNV12(int w, int h, const uint8_t* y, int yStride,
                         const uint8_t* uv, int uvStride) override;

    void setColorMatrix(const float mat[9]) override;
    void setBrightness(float brightness, float contrast) override;

    void getFrameData(int& w, int& h,
        std::vector<uint8_t>& y, std::vector<uint8_t>& u, std::vector<uint8_t>& v,
        std::array<float, 9>& mat, float& bright, float& contr);

private:
    std::mutex m_mutex;
    int m_videoW = 0, m_videoH = 0;
    std::vector<uint8_t> m_yData, m_uData, m_vData;
    std::array<float, 9> m_colorMat = {
        1.164f, 1.164f, 1.164f,
        0.0f, -0.392f, 2.017f,
        1.596f, -0.813f, 0.0f
    };
    float m_brightness = 0.0f;
    float m_contrast = 1.0f;
};
