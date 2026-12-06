#version 300 es
precision highp float;

void mainImage(out vec4 c, in vec2 p) {
    c = vec4(p / iResolution.xy, 0.5, 1.0);
}
