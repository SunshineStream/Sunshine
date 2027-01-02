/**
 * @file tests/unit/platform/linux/test_graphics.cpp
 * @brief Tests for Linux OpenGL framebuffer operations.
 */

#ifdef __linux__

  // test includes
  #include "../../../tests_common.h"

  // standard includes
  #include <array>
  #include <numeric>
  #include <utility>
  #include <vector>

  // local includes
  #include "src/platform/linux/graphics.h"
  #include "src/utility.h"

TEST(GlFramebufferTest, AttachesAndDetachesPlanesWithoutOpenGl32) {
  const auto saved = std::exchange(gl::ctx, {});
  const auto restore = util::fail_guard([&saved]() {
    gl::ctx = saved;
  });

  using attachment_t = std::pair<GLenum, GLuint>;
  static thread_local std::vector<attachment_t> attachments;
  attachments.clear();

  gl::ctx.GenFramebuffers = [](GLsizei count, GLuint *names) {
    std::iota(names, names + count, 1U);
  };
  gl::ctx.DeleteFramebuffers = [](GLsizei, const GLuint *) {
  };
  gl::ctx.BindFramebuffer = [](GLenum, GLuint) {
  };
  gl::ctx.BindTexture = [](GLenum, GLuint) {
  };
  gl::ctx.FramebufferTexture = [](GLenum, GLenum, GLuint, GLint) {
    ADD_FAILURE() << "GLAD leaves glFramebufferTexture unloaded before OpenGL 3.2";
  };
  gl::ctx.FramebufferTexture2D = [](GLenum target, GLenum attachment, GLenum textarget, GLuint texture, GLint level) {
    EXPECT_EQ(target, GL_FRAMEBUFFER);
    EXPECT_EQ(textarget, GL_TEXTURE_2D);
    EXPECT_EQ(level, 0);
    attachments.emplace_back(attachment, texture);
  };

  constexpr std::array textures {11U, 12U};
  auto buffers = gl::frame_buf_t::make(textures.size());
  buffers.bind(textures.begin(), textures.end());
  buffers.bind(nullptr, nullptr);

  const std::vector<attachment_t> expected {
    {GL_COLOR_ATTACHMENT0, textures[0]},
    {GL_COLOR_ATTACHMENT1, textures[1]},
    {GL_COLOR_ATTACHMENT0, 0},
    {GL_COLOR_ATTACHMENT1, 0},
  };
  EXPECT_EQ(attachments, expected);
}

#endif
