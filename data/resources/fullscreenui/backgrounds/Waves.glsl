void main()
{
  vec2 pos = v_tex0 - vec2(0.5);
  pos.x *= u_display_size.x / u_display_size.y;
  float time = u_time * 0.09;
  float pixel_width = u_rcp_display_size.y;

  // Normalize the theme's accent so only its hue matters, and square it for a more saturated variant.
  vec3 tint = u_accent_color.rgb / max(max(u_accent_color.r, u_accent_color.g), max(u_accent_color.b, 0.001));
  vec3 deep_tint = tint * tint;

  // Only the phase differs between ribbons, so rather than evaluating sin() for each of them, rotate a (sin, cos) pair
  // for each wave by the phase step.
  vec3 angles = pos.x * vec3(2.0, 3.2, 1.6) + time * vec3(-1.0, 0.65, 0.45);
  vec3 wave_sin = sin(angles);
  vec3 wave_cos = cos(angles);
  const vec3 STEP_SIN = vec3(0.3709205, 0.2628742, 0.3709205); // sin(0.38, 0.266, 0.38)
  const vec3 STEP_COS = vec3(0.9286646, 0.9648301, 0.9286646); // cos(0.38, 0.266, 0.38)

  // The colors don't depend on the ribbon, so sum up the weights and apply them at the end.
  // Body, body weighted by layer, rim, halo.
  vec4 weights = vec4(0.0);

  for (int i = 0; i < 6; i++)
  {
    float layer = float(i);
    float center = 0.12 + (layer - 2.5) * 0.018 + 0.10 * wave_sin.x + 0.045 * wave_sin.y;

    // The signed width lets each ribbon turn over and narrow into a fold.
    float width = 0.055 * wave_sin.z + 0.025;
    float half_width = abs(width);
    float offset = pos.y - center;
    float distance = abs(offset);

    // Same as fwidth(offset), using the derivative of center.
    float aa = pixel_width * (1.0 + abs(0.20 * wave_cos.x + 0.144 * wave_cos.y));
    float coverage = 1.0 - smoothstep(max(half_width - aa, 0.0), half_width + aa, distance);
    float surface = 1.0 - smoothstep(0.0, max(half_width, pixel_width), distance);

    float upper_edge = abs(offset - width);
    float lower_edge = abs(offset + width);
    float upper_rim = 1.0 - smoothstep(aa, aa * 3.0, upper_edge);
    float lower_rim = 1.0 - smoothstep(aa, aa * 2.0, lower_edge);
    float glow = exp(-upper_edge * upper_edge / 0.00045);

    // Fade the highlights at the folds, where the two edges meet.
    float fold = smoothstep(0.0, 0.025, half_width);
    float strength = 0.55 + layer * 0.075;
    float body = coverage * (0.055 + surface * 0.10);
    float rim = (upper_rim * 0.22 + lower_rim * 0.07) * fold;
    float halo = glow * 0.08 * fold;
    weights += vec4(body, body * (layer / 5.0), rim, halo) * strength;

    vec3 next_sin = wave_sin * STEP_COS + wave_cos * STEP_SIN;
    wave_cos = wave_cos * STEP_COS - wave_sin * STEP_SIN;
    wave_sin = next_sin;
  }

  vec2 light_pos = pos - vec2(0.35, 0.12);
  float spot = exp(-dot(light_pos, light_pos) * 2.5);
  vec2 vignette_pos = v_tex0 - vec2(0.5);
  float vignette = dot(vignette_pos, vignette_pos);
  vec3 color;

  // The vignette gently darkens the corners without changing the ribbons' proportions.
  if (u_light_theme < 0.5)
  {
    // A subdued gradient of the accent keeps menu text readable above the waves.
    vec3 rim_color = mix(vec3(1.0), tint, 0.7) * 0.85;
    color = deep_tint * (0.035 + 0.07 * v_tex0.y + 0.065 * spot);
    color += deep_tint * (0.50 * (weights.x - weights.y) + 0.45 * weights.w);
    color += tint * (0.68 * weights.y) + rim_color * weights.z;
    color *= 1.0 - vignette * 0.55;
  }
  else
  {
    // Light themes use a pale gradient instead, with the ribbons tinting it.
    color = vec3(0.95 - 0.02 * v_tex0.y) - (vec3(1.0) - tint) * (0.05 + 0.12 * v_tex0.y - 0.05 * spot);
    color -= (vec3(1.0) - tint * 0.8) * dot(weights.xzw, vec3(1.2, 0.55, 0.6));
    color *= 1.0 - vignette * 0.20;
  }

  o_col0 = vec4(color, 1.0);
}
