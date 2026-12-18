/* win_gles.h -- declarations for the graphics-side Win32 stubs this module
 * implements: opengl32 (84), glu32 (2), d3d8 (1) and gdi32 (29).
 *
 * Generated once from port/win32/imports.json and kept in sync by
 * test/build_test.py --check-inventory.  Generated code calls these as
 * win_<dll>_<name>(cpu); see include/win32.h for the calling contract.
 */
#ifndef WIN_GLES_H
#define WIN_GLES_H
#include "win32.h"

/* win32.h #undefs WIN32_STUB at the end of its stub list, so re-declare it
 * locally (identical definition) for the graphics-side prototypes below. */
#ifndef WIN32_STUB
#define WIN32_STUB(fn) void fn(struct cpu *cpu)
#define WIN_GLES_LOCAL_STUB_MACRO
#endif

/* ---- opengl32 (84) ---- */
WIN32_STUB(win_opengl32_glGetTexEnviv);
WIN32_STUB(win_opengl32_wglMakeCurrent);
WIN32_STUB(win_opengl32_wglGetProcAddress);
WIN32_STUB(win_opengl32_glTexEnvfv);
WIN32_STUB(win_opengl32_glTexEnvi);
WIN32_STUB(win_opengl32_glStencilMask);
WIN32_STUB(win_opengl32_glFogf);
WIN32_STUB(win_opengl32_glFogiv);
WIN32_STUB(win_opengl32_glAlphaFunc);
WIN32_STUB(win_opengl32_glBlendFunc);
WIN32_STUB(win_opengl32_glColorMask);
WIN32_STUB(win_opengl32_glClear);
WIN32_STUB(win_opengl32_glClearStencil);
WIN32_STUB(win_opengl32_glClearColor);
WIN32_STUB(win_opengl32_glGetError);
WIN32_STUB(win_opengl32_glClearDepth);
WIN32_STUB(win_opengl32_glDepthMask);
WIN32_STUB(win_opengl32_glTranslatef);
WIN32_STUB(win_opengl32_glLoadIdentity);
WIN32_STUB(win_opengl32_glMatrixMode);
WIN32_STUB(win_opengl32_glViewport);
WIN32_STUB(win_opengl32_glShadeModel);
WIN32_STUB(win_opengl32_glEnable);
WIN32_STUB(win_opengl32_glDepthFunc);
WIN32_STUB(win_opengl32_glFrontFace);
WIN32_STUB(win_opengl32_glFrustum);
WIN32_STUB(win_opengl32_wglCreateContext);
WIN32_STUB(win_opengl32_wglDeleteContext);
WIN32_STUB(win_opengl32_glDrawPixels);
WIN32_STUB(win_opengl32_glRasterPos2i);
WIN32_STUB(win_opengl32_glReadPixels);
WIN32_STUB(win_opengl32_glEnd);
WIN32_STUB(win_opengl32_glVertex3f);
WIN32_STUB(win_opengl32_glColor3f);
WIN32_STUB(win_opengl32_glBegin);
WIN32_STUB(win_opengl32_glDisable);
WIN32_STUB(win_opengl32_glPopAttrib);
WIN32_STUB(win_opengl32_glGetFloatv);
WIN32_STUB(win_opengl32_glVertex3fv);
WIN32_STUB(win_opengl32_glNormal3fv);
WIN32_STUB(win_opengl32_glTexCoord2fv);
WIN32_STUB(win_opengl32_glTexCoord2f);
WIN32_STUB(win_opengl32_glTexCoord4fv);
WIN32_STUB(win_opengl32_glTexCoord3fv);
WIN32_STUB(win_opengl32_glDrawElements);
WIN32_STUB(win_opengl32_glCallList);
WIN32_STUB(win_opengl32_glEndList);
WIN32_STUB(win_opengl32_glNewList);
WIN32_STUB(win_opengl32_glDisableClientState);
WIN32_STUB(win_opengl32_glEnableClientState);
WIN32_STUB(win_opengl32_glNormalPointer);
WIN32_STUB(win_opengl32_glColorPointer);
WIN32_STUB(win_opengl32_glTexCoordPointer);
WIN32_STUB(win_opengl32_glVertexPointer);
WIN32_STUB(win_opengl32_glDeleteTextures);
WIN32_STUB(win_opengl32_glGenTextures);
WIN32_STUB(win_opengl32_glTexParameterf);
WIN32_STUB(win_opengl32_glTexParameteri);
WIN32_STUB(win_opengl32_glCopyTexImage2D);
WIN32_STUB(win_opengl32_glCopyTexSubImage2D);
WIN32_STUB(win_opengl32_glTexEnvf);
WIN32_STUB(win_opengl32_glTexGenfv);
WIN32_STUB(win_opengl32_glTexGeni);
WIN32_STUB(win_opengl32_glPolygonMode);
WIN32_STUB(win_opengl32_glLightfv);
WIN32_STUB(win_opengl32_glLightf);
WIN32_STUB(win_opengl32_glLightModelfv);
WIN32_STUB(win_opengl32_glMaterialfv);
WIN32_STUB(win_opengl32_glPushMatrix);
WIN32_STUB(win_opengl32_glCullFace);
WIN32_STUB(win_opengl32_glHint);
WIN32_STUB(win_opengl32_glFogi);
WIN32_STUB(win_opengl32_glGetIntegerv);
WIN32_STUB(win_opengl32_glGetString);
WIN32_STUB(win_opengl32_glLoadMatrixf);
WIN32_STUB(win_opengl32_glPopMatrix);
WIN32_STUB(win_opengl32_glGetTexLevelParameteriv);
WIN32_STUB(win_opengl32_glBindTexture);
WIN32_STUB(win_opengl32_glTexImage2D);
WIN32_STUB(win_opengl32_glColor4f);
WIN32_STUB(win_opengl32_glVertex2f);
WIN32_STUB(win_opengl32_glStencilFunc);
WIN32_STUB(win_opengl32_glStencilOp);
WIN32_STUB(win_opengl32_glPushAttrib);

/* ---- glu32 (2) ---- */
WIN32_STUB(win_glu32_gluErrorString);
WIN32_STUB(win_glu32_gluOrtho2D);

/* ---- d3d8 (1) ---- */
WIN32_STUB(win_d3d8_Direct3DCreate8);

/* ---- gdi32 (29) ---- */
WIN32_STUB(win_gdi32_Rectangle);
WIN32_STUB(win_gdi32_CreateFontA);
WIN32_STUB(win_gdi32_SetTextAlign);
WIN32_STUB(win_gdi32_GetTextExtentPoint32W);
WIN32_STUB(win_gdi32_TextOutW);
WIN32_STUB(win_gdi32_GetPixel);
WIN32_STUB(win_gdi32_DeleteObject);
WIN32_STUB(win_gdi32_SetBkColor);
WIN32_STUB(win_gdi32_SetTextColor);
WIN32_STUB(win_gdi32_CreateSolidBrush);
WIN32_STUB(win_gdi32_GetDeviceCaps);
WIN32_STUB(win_gdi32_SelectObject);
WIN32_STUB(win_gdi32_DescribePixelFormat);
WIN32_STUB(win_gdi32_SetDeviceGammaRamp);
WIN32_STUB(win_gdi32_GetDeviceGammaRamp);
WIN32_STUB(win_gdi32_SwapBuffers);
WIN32_STUB(win_gdi32_SetPixelFormat);
WIN32_STUB(win_gdi32_ChoosePixelFormat);
WIN32_STUB(win_gdi32_CreateFontIndirectA);
WIN32_STUB(win_gdi32_DeleteDC);
WIN32_STUB(win_gdi32_SetBkMode);
WIN32_STUB(win_gdi32_CreateDIBSection);
WIN32_STUB(win_gdi32_CreateCompatibleDC);
WIN32_STUB(win_gdi32_GetObjectA);
WIN32_STUB(win_gdi32_StretchBlt);
WIN32_STUB(win_gdi32_GetDIBits);
WIN32_STUB(win_gdi32_SetPixel);
WIN32_STUB(win_gdi32_CreateCompatibleBitmap);
WIN32_STUB(win_gdi32_SetStretchBltMode);

/* ---- extra entry points the layer provides beyond the imported set ---- */
WIN32_STUB(win_opengl32_glRotatef);
WIN32_STUB(win_opengl32_glScalef);
WIN32_STUB(win_opengl32_glOrtho);
WIN32_STUB(win_opengl32_glMultMatrixf);
WIN32_STUB(win_opengl32_glColor4ub);
WIN32_STUB(win_opengl32_glNormal3f);
WIN32_STUB(win_opengl32_glTexCoord3f);
WIN32_STUB(win_opengl32_glTexCoord1f);
WIN32_STUB(win_opengl32_glBlendEquation);
WIN32_STUB(win_opengl32_glScissor);
WIN32_STUB(win_opengl32_glDepthRange);
WIN32_STUB(win_opengl32_glFinish);
WIN32_STUB(win_opengl32_glFlush);
WIN32_STUB(win_opengl32_glPixelStorei);
WIN32_STUB(win_opengl32_glTexSubImage2D);
WIN32_STUB(win_opengl32_glDrawArrays);
WIN32_STUB(win_opengl32_glIsEnabled);
WIN32_STUB(win_opengl32_glTexParameterfv);
WIN32_STUB(win_opengl32_glColor3fv);
WIN32_STUB(win_opengl32_glColor4fv);
WIN32_STUB(win_glu32_gluPerspective);
WIN32_STUB(win_glu32_gluLookAt);
WIN32_STUB(win_gdi32_BitBlt);

#ifdef WIN_GLES_LOCAL_STUB_MACRO
#undef WIN32_STUB
#undef WIN_GLES_LOCAL_STUB_MACRO
#endif

#endif /* WIN_GLES_H */
