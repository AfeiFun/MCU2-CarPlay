#pragma once

namespace carplay {

// Compiles and links a GLES2 program with attribute 0 bound to "a_pos". Returns 0 on failure.
unsigned link_gl_program(const char* vertex_src, const char* fragment_src);

} // namespace carplay
