#include "VideoRenderItem.h"
#include <QOpenGLFunctions>
#include <QOpenGLShaderProgram>
#include <QQuickWindow>
#include <QOpenGLFramebufferObject>

// YUV3 平面 → RGB shader，矩阵从 CPU 传 uniform
static const char* vertexShaderSource = R"(
    attribute vec4 vertexIn;
    attribute vec2 textureIn;
    varying vec2 textureOut;
    void main(void) {
        gl_Position = vertexIn;
        textureOut = textureIn;
    }
)";

static const char* fragmentShaderSource = R"(
    varying vec2 textureOut;
    uniform sampler2D tex_y;
    uniform sampler2D tex_u;
    uniform sampler2D tex_v;
    uniform mat3 u_matrix;      // YUV→RGB 矩阵
    uniform float u_brightness; // 亮度补偿
    uniform float u_contrast;   // 对比度补偿
    uniform vec2 u_uvScale;     // UV 纹理缩放（处理半分辨率）

    void main(void) {
        vec3 yuv;
        vec2 uvCoord = textureOut * u_uvScale;

        // TV range 偏移：Y 减 16/255，UV 减 128/255
        yuv.x = texture2D(tex_y, textureOut).r - 0.0627;
        yuv.y = texture2D(tex_u, uvCoord).r - 0.5;
        yuv.z = texture2D(tex_v, uvCoord).r - 0.5;

        vec3 rgb = u_matrix * yuv;

        // 亮度/对比度补偿（HDR）
        rgb = (rgb - 0.5) * u_contrast + 0.5 + u_brightness;

        gl_FragColor = vec4(rgb, 1.0);
    }
)";

class VideoRenderer : public QQuickFramebufferObject::Renderer, protected QOpenGLFunctions
{
public:
    VideoRenderer() {
        initializeOpenGLFunctions();
        m_program.addShaderFromSourceCode(QOpenGLShader::Vertex, vertexShaderSource);
        m_program.addShaderFromSourceCode(QOpenGLShader::Fragment, fragmentShaderSource);
        m_program.link();

        m_vertexInLoc = m_program.attributeLocation("vertexIn");
        m_textureInLoc = m_program.attributeLocation("textureIn");
        m_matrixLoc = m_program.uniformLocation("u_matrix");
        m_brightLoc = m_program.uniformLocation("u_brightness");
        m_contrLoc = m_program.uniformLocation("u_contrast");
        m_uvScaleLoc = m_program.uniformLocation("u_uvScale");

        glGenTextures(3, m_texs);
    }

    ~VideoRenderer() { glDeleteTextures(3, m_texs); }

    void synchronize(QQuickFramebufferObject *item) override {
        VideoRenderItem *pItem = static_cast<VideoRenderItem *>(item);
        pItem->getFrameData(m_renderW, m_renderH, m_renderY, m_renderU, m_renderV,
            m_matrix, m_brightness, m_contrast);
    }

    void render() override {
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glDisable(GL_FRAMEBUFFER_SRGB);

        m_program.bind();
        glUniformMatrix3fv(m_matrixLoc, 1, GL_FALSE, m_matrix.data());
        m_program.setUniformValue(m_brightLoc, m_brightness);
        m_program.setUniformValue(m_contrLoc, m_contrast);
        m_program.setUniformValue(m_uvScaleLoc,
            m_renderYw > 0 ? (float)m_renderW / m_renderYw : 1.0f,
            m_renderUh > 0 ? (float)m_renderH / m_renderUh : 1.0f);

        static const GLfloat vertices[] = {
            -1.0f, -1.0f,  1.0f, -1.0f,
            -1.0f,  1.0f,  1.0f,  1.0f,
        };
        static const GLfloat texCoords[] = {
            0.0f, 0.0f,  1.0f, 0.0f,
            0.0f, 1.0f,  1.0f, 1.0f,
        };

        glVertexAttribPointer(m_vertexInLoc, 2, GL_FLOAT, GL_FALSE, 0, vertices);
        glEnableVertexAttribArray(m_vertexInLoc);
        glVertexAttribPointer(m_textureInLoc, 2, GL_FLOAT, GL_FALSE, 0, texCoords);
        glEnableVertexAttribArray(m_textureInLoc);

        if (m_renderW > 0 && !m_renderY.empty()) {
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            auto upload = [&](GLuint tex, int w, int h, const uint8_t* d) {
                glActiveTexture(GL_TEXTURE0 + tex);
                glBindTexture(GL_TEXTURE_2D, m_texs[tex]);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RED, w, h, 0, GL_RED, GL_UNSIGNED_BYTE, d);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            };
            upload(0, m_renderYw > 0 ? m_renderYw : m_renderW, m_renderYh > 0 ? m_renderYh : m_renderH, m_renderY.data());
            m_program.setUniformValue("tex_y", 0);
            upload(1, m_renderUw > 0 ? m_renderUw : m_renderW/2, m_renderUh > 0 ? m_renderUh : m_renderH/2, m_renderU.data());
            m_program.setUniformValue("tex_u", 1);
            upload(2, m_renderVw > 0 ? m_renderVw : m_renderW/2, m_renderVh > 0 ? m_renderVh : m_renderH/2, m_renderV.data());
            m_program.setUniformValue("tex_v", 2);
        }

        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        m_program.release();
    }

    QOpenGLFramebufferObject *createFramebufferObject(const QSize &size) override {
        return new QOpenGLFramebufferObject(size, QOpenGLFramebufferObject::NoAttachment);
    }

private:
    QOpenGLShaderProgram m_program;
    GLuint m_texs[3] = {};
    int m_vertexInLoc = 0, m_textureInLoc = 0;
    int m_matrixLoc = 0, m_brightLoc = 0, m_contrLoc = 0, m_uvScaleLoc = 0;

    int m_renderW = 0, m_renderH = 0;
    int m_renderYw = 0, m_renderYh = 0, m_renderUw = 0, m_renderUh = 0, m_renderVw = 0, m_renderVh = 0;
    std::vector<uint8_t> m_renderY, m_renderU, m_renderV;
    std::array<float, 9> m_matrix = {};
    float m_brightness = 0, m_contrast = 1.0f;
};

VideoRenderItem::VideoRenderItem(QQuickItem *parent) : QQuickFramebufferObject(parent) {}

QQuickFramebufferObject::Renderer *VideoRenderItem::createRenderer() const {
    return new VideoRenderer();
}

VideoSubmitResult VideoRenderItem::updateFrame(int width, int height,
    const uint8_t* yData, const uint8_t* uData, const uint8_t* vData,
    int yStride, int uvStride)
{
    if (width <= 0 || height <= 0 || !yData || !uData || !vData)
        return VideoSubmitResult::Failed;
    std::lock_guard<std::mutex> lock(m_mutex);
    m_videoW = width;
    m_videoH = height;

    int yS = yStride > 0 ? yStride : width;
    int uvS = uvStride > 0 ? uvStride : width / 2;

    if (yS == width) {
        m_yData.assign(yData, yData + width * height);
    } else {
        m_yData.resize(width * height);
        for (int i = 0; i < height; i++) memcpy(m_yData.data() + i*width, yData + i*yS, width);
    }
    if (uvS == width/2) {
        m_uData.assign(uData, uData + (width/2)*(height/2));
        m_vData.assign(vData, vData + (width/2)*(height/2));
    } else {
        m_uData.resize((width/2)*(height/2));
        m_vData.resize((width/2)*(height/2));
        for (int i = 0; i < height/2; i++) {
            memcpy(m_uData.data() + i*(width/2), uData + i*uvS, width/2);
            memcpy(m_vData.data() + i*(width/2), vData + i*uvS, width/2);
        }
    }
    QMetaObject::invokeMethod(const_cast<VideoRenderItem*>(this), "update", Qt::QueuedConnection);
    return VideoSubmitResult::Accepted;
}

VideoSubmitResult VideoRenderItem::updateFrameNV12(int w, int h,
    const uint8_t* y, int yStride,
    const uint8_t* uv, int uvStride)
{
    // NV12→YUV420P: UV 交错平面拆分为独立 U/V（CPU 轻量 deinterleave）
    int us = uvStride > 0 ? uvStride : w;
    int szU = (w/2) * (h/2);
    std::vector<uint8_t> uPlane(szU), vPlane(szU);
    for (int row = 0; row < h/2; row++) {
        const uint8_t* src = uv + row * us;
        uint8_t* dstU = uPlane.data() + row * (w/2);
        uint8_t* dstV = vPlane.data() + row * (w/2);
        for (int col = 0; col < w/2; col++) {
            dstU[col] = src[col * 2];
            dstV[col] = src[col * 2 + 1];
        }
    }
    return updateFrame(w, h, y, uPlane.data(), vPlane.data(), yStride, w/2);
}

void VideoRenderItem::setColorMatrix(const float mat[9]) {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::copy(mat, mat + 9, m_colorMat.begin());
}

void VideoRenderItem::setBrightness(float brightness, float contrast) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_brightness = brightness;
    m_contrast = contrast;
}

void VideoRenderItem::getFrameData(int& w, int& h,
    std::vector<uint8_t>& y, std::vector<uint8_t>& u, std::vector<uint8_t>& v,
    std::array<float, 9>& mat, float& bright, float& contr)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    w = m_videoW;
    h = m_videoH;
    y = m_yData; u = m_uData; v = m_vData;
    mat = m_colorMat;
    bright = m_brightness;
    contr = m_contrast;
}
