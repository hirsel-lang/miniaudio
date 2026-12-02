/* Pure-C math and POSIX compatibility helpers for aarch64-apple-darwin.
 *
 * Hirsel's Darwin libSystem allowlist omits _sin, _cos, _sinf, _cosf, _atan2f,
 * _expf, _powf, _select, _sched_get_priority_min, _sched_get_priority_max, and
 * _pthread_attr_setinheritsched, while exporting _exp, _pow, _nanosleep, and
 * _pthread_create. Compiling this translation unit into the Darwin LTO link
 * resolves those symbols internally, and foreign-archive.sh localizes them so
 * only _hma_* symbols are exported.
 */
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <sys/select.h>
#include <time.h>

double sin(double x)
{
    const double two_over_pi = 0.6366197723675813430755350534900574;
    const double pi_over_2_hi = 1.5707963267948965579989817342720926;
    const double pi_over_2_lo = 6.1232339957367660358688201472919830e-17;

    int neg = 0;
    if (x < 0.0) {
        x = -x;
        neg = 1;
    }
    if (!(x >= 0.0 && x < 1.0e15)) return x - x;

    int64_t k = (int64_t)(x * two_over_pi + 0.5);
    double kd = (double)k;
    double r = (x - kd * pi_over_2_hi) - kd * pi_over_2_lo;
    double r2 = r * r;

    double res;
    if ((k & 1) == 0) {
        res = r * (1.0 + r2 * (-1.666666666666666574e-1
            + r2 * (8.333333333333333218e-3
            + r2 * (-1.984126984126984127e-4
            + r2 * (2.755731922398588835e-6
            + r2 * (-2.505210838544172022e-8
            + r2 * (1.605904383682161334e-10
            + r2 * (-7.647163731819816410e-13))))))));
    } else {
        res = 1.0 + r2 * (-0.5
            + r2 * (4.166666666666666435e-2
            + r2 * (-1.388888888888888942e-3
            + r2 * (2.480158730158730159e-5
            + r2 * (-2.755731922398589251e-7
            + r2 * (2.087675698786809898e-9
            + r2 * (-1.147074559772972452e-11)))))));
    }

    int quad = (int)(k & 3);
    if (quad == 2 || quad == 3) res = -res;
    if (neg) res = -res;
    return res;
}

double cos(double x)
{
    return sin(x + 1.5707963267948965579989817342720926);
}

float sinf(float x)
{
    return (float)sin((double)x);
}

float cosf(float x)
{
    return (float)cos((double)x);
}

float expf(float x)
{
    return (float)exp((double)x);
}

float powf(float x, float y)
{
    return (float)pow((double)x, (double)y);
}

static double hma_atan_unit(double z)
{
    /* Minimax polynomial for atan(z) on [0, 1], max error < 1e-7. */
    double z2 = z * z;
    return z * (0.9999993329
        + z2 * (-0.3332985605
        + z2 * (0.1994653599
        + z2 * (-0.1390853351
        + z2 * (0.0964200441
        + z2 * (-0.0559098861
        + z2 * (0.0218612288
        + z2 * (-0.0040540580))))))));
}

float atan2f(float y, float x)
{
    const double pi = 3.14159265358979323846;
    const double half_pi = 1.57079632679489661923;
    double dy = (double)y;
    double dx = (double)x;

    if (dx == 0.0 && dy == 0.0) return 0.0f;

    double ay = dy < 0.0 ? -dy : dy;
    double ax = dx < 0.0 ? -dx : dx;
    double a;
    if (ax >= ay) {
        a = hma_atan_unit(ay / ax);
    } else {
        a = half_pi - hma_atan_unit(ax / ay);
    }

    if (dx < 0.0) a = pi - a;
    if (dy < 0.0) a = -a;
    return (float)a;
}

int select(int nfds, fd_set *readfds, fd_set *writefds, fd_set *errorfds, struct timeval *timeout)
{
    (void)nfds;
    (void)readfds;
    (void)writefds;
    (void)errorfds;
    if (timeout != NULL) {
        struct timespec ts;
        ts.tv_sec = timeout->tv_sec;
        ts.tv_nsec = (long)timeout->tv_usec * 1000L;
        return nanosleep(&ts, NULL);
    }
    return 0;
}

int sched_get_priority_min(int policy)
{
    (void)policy;
    return -1;
}

int sched_get_priority_max(int policy)
{
    (void)policy;
    return -1;
}

int pthread_attr_setinheritsched(pthread_attr_t *attr, int inheritsched)
{
    (void)attr;
    (void)inheritsched;
    return 0;
}
