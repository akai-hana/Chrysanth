// Animated Shadertoy shader used by the render smoke tests.
void mainImage(out vec4 fragColor, in vec2 fragCoord) {
    vec2 uv = fragCoord / iResolution.xy;
    fragColor = vec4(0.5 + 0.5 * sin(iTime + uv.xyx * 3.0), 1.0);
}
