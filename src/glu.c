#define _GNU_SOURCE
#include <dlfcn.h>

/*
 * The games call GLU directly with the stack only 4-byte aligned, and a GLU
 * built for SSE crashes on that. Passing the calls through here realigns
 * the stack first (the preload is built with -mincoming-stack-boundary=2).
 */

#define REAL(name) \
    static __typeof__(&name) real; \
    if (!real) real = (__typeof__(&name))dlsym(RTLD_NEXT, #name)

void gluLookAt(double ex, double ey, double ez, double cx, double cy, double cz,
               double ux, double uy, double uz)
{
    REAL(gluLookAt);
    if (real) real(ex, ey, ez, cx, cy, cz, ux, uy, uz);
}

void gluPerspective(double fovy, double aspect, double znear, double zfar)
{
    REAL(gluPerspective);
    if (real) real(fovy, aspect, znear, zfar);
}

int gluProject(double objx, double objy, double objz, const double model[16],
               const double proj[16], const int view[4], double *winx, double *winy, double *winz)
{
    REAL(gluProject);
    return real ? real(objx, objy, objz, model, proj, view, winx, winy, winz) : 0;
}

int gluBuild2DMipmaps(unsigned target, int internal_format, int width, int height,
                      unsigned format, unsigned type, const void *data)
{
    REAL(gluBuild2DMipmaps);
    return real ? real(target, internal_format, width, height, format, type, data) : 0;
}

const unsigned char *gluErrorString(unsigned error)
{
    REAL(gluErrorString);
    return real ? real(error) : (const unsigned char *)"";
}
