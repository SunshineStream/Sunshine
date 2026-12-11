#version 300 es

#ifdef GL_ES
precision mediump float;
#endif

uniform float width_i;

// The two horizontally neighbouring source points averaged into one chroma sample.
out vec2 tex_left;
out vec2 tex_right;

// Where to sample the captured screen for a point of the encoded picture, both in texture coordinates
// (0,0 is the first pixel of the first row). rotation counts quarter turns, counter-clockwise, that
// turn the capture upright: 0 none, 1 when the screen shows its picture turned 90° clockwise (its top
// on the right), 2 upside down, 3 turned 90° counter-clockwise. The cursor pass leaves it at 0.
uniform int rotation;

vec2 source_coord(vec2 t) {
	if (rotation == 1) return vec2(1.0 - t.y, t.x);
	if (rotation == 2) return vec2(1.0 - t.x, 1.0 - t.y);
	if (rotation == 3) return vec2(t.y, 1.0 - t.x);
	return t;
}
//--------------------------------------------------------------------------------------
// Vertex Shader
//--------------------------------------------------------------------------------------
void main()
{
	float idHigh = float(gl_VertexID >> 1);
	float idLow = float(gl_VertexID & int(1));

	float x = idHigh * 4.0 - 1.0;
	float y = idLow * 4.0 - 1.0;

	float u_right = idHigh * 2.0;
	float u_left = u_right - width_i;
	float v = idLow * 2.0;

	tex_left = source_coord(vec2(u_left, v));
	tex_right = source_coord(vec2(u_right, v));
	gl_Position = vec4(x, y, 0.0, 1.0);
}
