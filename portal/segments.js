// @description Wiring check: each segment in its own colour, first LED white, a dot runs along it
// @tags test,segments
// Segments - wiring check for a custom form. Every segment gets its own
// colour (seg % 6: red, green, blue, amber, magenta, cyan). The first LED of
// each segment is white, and a white dot runs along the segment, so the
// direction and the order of the LEDs show at a glance.

function shade(x, y, idx, frame, base, params) {
  let dot = floor(time / 120) % (sw * sh);
  let c = seg % 6;
  if (sidx == 0) {
    emit(255, 255, 255);
  } else if (sidx == dot) {
    emit(255, 255, 255);
  } else if (c == 0) {
    emit(200, 0, 0);
  } else if (c == 1) {
    emit(0, 200, 0);
  } else if (c == 2) {
    emit(0, 0, 200);
  } else if (c == 3) {
    emit(200, 160, 0);
  } else if (c == 4) {
    emit(200, 0, 200);
  } else {
    emit(0, 200, 200);
  }
}
