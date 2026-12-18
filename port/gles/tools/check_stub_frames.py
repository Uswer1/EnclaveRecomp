import io
import re

SIG = {
    # opengl32: stack slots popped (doubles count as two slots)
    'glGetTexEnviv': 3, 'wglMakeCurrent': 2, 'wglGetProcAddress': 1,
    'glTexEnvfv': 3, 'glTexEnvi': 3, 'glStencilMask': 1, 'glFogf': 2,
    'glFogiv': 2, 'glAlphaFunc': 2, 'glBlendFunc': 2, 'glColorMask': 4,
    'glClear': 1, 'glClearStencil': 1, 'glClearColor': 4, 'glGetError': 0,
    'glClearDepth': 2, 'glDepthMask': 1, 'glTranslatef': 3,
    'glLoadIdentity': 0, 'glMatrixMode': 1, 'glViewport': 4, 'glShadeModel': 1,
    'glEnable': 1, 'glDepthFunc': 1, 'glFrontFace': 1, 'glFrustum': 12,
    'wglCreateContext': 1, 'wglDeleteContext': 1, 'glDrawPixels': 5,
    'glRasterPos2i': 2, 'glReadPixels': 7, 'glEnd': 0, 'glVertex3f': 3,
    'glColor3f': 3, 'glBegin': 1, 'glDisable': 1, 'glPopAttrib': 0,
    'glGetFloatv': 2, 'glVertex3fv': 1, 'glNormal3fv': 1, 'glTexCoord2fv': 1,
    'glTexCoord2f': 2, 'glTexCoord4fv': 1, 'glTexCoord3fv': 1,
    'glDrawElements': 4, 'glCallList': 1, 'glEndList': 0, 'glNewList': 2,
    'glDisableClientState': 1, 'glEnableClientState': 1, 'glNormalPointer': 3,
    'glColorPointer': 4, 'glTexCoordPointer': 4, 'glVertexPointer': 4,
    'glDeleteTextures': 2, 'glGenTextures': 2, 'glTexParameterf': 3,
    'glTexParameteri': 3, 'glCopyTexImage2D': 8, 'glCopyTexSubImage2D': 8,
    'glTexEnvf': 3, 'glTexGenfv': 3, 'glTexGeni': 3, 'glPolygonMode': 2,
    'glLightfv': 3, 'glLightf': 3, 'glLightModelfv': 2, 'glMaterialfv': 3,
    'glPushMatrix': 0, 'glCullFace': 1, 'glHint': 2, 'glFogi': 2,
    'glGetIntegerv': 2, 'glGetString': 1, 'glLoadMatrixf': 1,
    'glPopMatrix': 0, 'glGetTexLevelParameteriv': 4, 'glBindTexture': 2,
    'glTexImage2D': 9, 'glColor4f': 4, 'glVertex2f': 2, 'glStencilFunc': 3,
    'glStencilOp': 3, 'glPushAttrib': 1,
    # glu32
    'gluErrorString': 1, 'gluOrtho2D': 8, 'gluPerspective': 8, 'gluLookAt': 9,
    # d3d8
    'Direct3DCreate8': 1,
    # gdi32
    'Rectangle': 5, 'CreateFontA': 14, 'SetTextAlign': 2,
    'GetTextExtentPoint32W': 4, 'TextOutW': 5, 'GetPixel': 3,
    'DeleteObject': 1, 'SetBkColor': 2, 'SetTextColor': 2,
    'CreateSolidBrush': 1, 'GetDeviceCaps': 2, 'SelectObject': 2,
    'DescribePixelFormat': 4, 'SetDeviceGammaRamp': 2, 'GetDeviceGammaRamp': 2,
    'SwapBuffers': 1, 'SetPixelFormat': 3, 'ChoosePixelFormat': 2,
    'CreateFontIndirectA': 1, 'DeleteDC': 1, 'SetBkMode': 2,
    'CreateDIBSection': 6, 'CreateCompatibleDC': 1, 'GetObjectA': 3,
    'StretchBlt': 11, 'GetDIBits': 7, 'SetPixel': 4,
    'CreateCompatibleBitmap': 3, 'SetStretchBltMode': 2, 'BitBlt': 9,
    'glRotatef': 4, 'glScalef': 3, 'glOrtho': 12, 'glMultMatrixf': 1,
    'glColor4ub': 4, 'glNormal3f': 3, 'glTexCoord3f': 3, 'glTexCoord1f': 1,
    'glBlendEquation': 1, 'glScissor': 4, 'glDepthRange': 4, 'glFinish': 0,
    'glFlush': 0, 'glPixelStorei': 2, 'glTexSubImage2D': 9,
    'glDrawArrays': 3, 'glIsEnabled': 1, 'glTexParameterfv': 3,
    'glColor3fv': 3, 'glColor4fv': 4,
}


def check(cfile_text):
    """Return [(symbol, expected, found_set)] for every stdcall frame mismatch."""
    bad = []
    # split the file into stub bodies
    starts = [(m.start(), m.group(1)) for m in
              re.finditer(r'^void\s+(win_[A-Za-z0-9_]+)\s*\(\s*struct cpu\s*\*\s*cpu\s*\)\s*\{',
                          cfile_text, re.M)]
    for i, (pos, sym) in enumerate(starts):
        end = starts[i + 1][0] if i + 1 < len(starts) else len(cfile_text)
        body = cfile_text[pos:end]
        short = sym.split('_', 2)[2]
        glname = short
        for prefix in ('win_opengl32_', 'win_gdi32_', 'win_glu32_', 'win_d3d8_'):
            if sym.startswith(prefix):
                glname = sym[len(prefix):]
        if glname not in SIG:
            bad.append((sym, 'n/a', {'missing from the signature table'}))
            continue
        found = set(int(x) for x in re.findall(r'\b(?:WEND|WRET)\s*\(\s*cpu\s*,\s*(\d+)', body))
        if found and found != {SIG[glname]}:
            bad.append((sym, SIG[glname], found))
        if not found:
            bad.append((sym, SIG[glname], {'no WEND/WRET'}))
    return bad


def main():
    import glob
    total = 0
    for path in glob.glob(os.path.join(os.path.dirname(__file__), '..', 'src', 'win_*.c')):
        text = io.open(path, encoding='utf-8').read()
        bad = check(text)
        total += len(bad)
        print('%s: %d stub frame mismatches' % (os.path.basename(path), len(bad)))
        for sym, exp, found in bad:
            print('   %-40s expected %s, found %s' % (sym, exp, sorted(found)))
    return 1 if total else 0


if __name__ == '__main__':
    import os
    import sys
    sys.exit(main())
