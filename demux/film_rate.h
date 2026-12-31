#pragma once

// The pictures a second of a video, from the times of some of its pictures (in any
// order, some may be missing). told: what the file says, 0 if nothing. *measured is set
// to whether the times decided; without that the answer is told, unless it is known to
// be rounded. times[] is sorted.
double mp_film_rate(double *times, int num, double told, bool *measured);
