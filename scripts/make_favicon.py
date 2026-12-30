"""Favicon de n2k-mux : carré noir arrondi, « n2k » doré en gras italique, et sous le texte
trois voies qui se rejoignent en une (le multiplexage). Dessiné à 512 px puis réduit ;
en 16 px, le texte seul, plus grand.

N'est relancé que si le dessin change (src/favicon.ico est versionné) :
    python3 -I scripts/make_favicon.py src/favicon.ico
Demande Pillow et la police Liberation Sans (paquet fonts-liberation).

Le même dessin en vectoriel, pour l'en-tête de src/web_page.html (à y recopier) :
    python3 -I scripts/make_favicon.py --svg
Demande en plus fontTools : le texte y est en tracés, sans police à charger."""
import sys
from PIL import Image, ImageDraw, ImageFont, ImageChops

S = 512
FONT = "/usr/share/fonts/truetype/liberation/LiberationSans-BoldItalic.ttf"
OR_HAUT, OR_BAS = (255, 226, 77), (245, 176, 0)

def degrade(w, h):
    g = Image.new("RGB", (1, h))
    for y in range(h):
        t = y / (h - 1)
        g.putpixel((0, y), tuple(round(a + (b - a) * t) for a, b in zip(OR_HAUT, OR_BAS)))
    return g.resize((w, h))

def icone(symbole=True):
    im = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    ImageDraw.Draw(im).rounded_rectangle((0, 0, S - 1, S - 1), radius=int(S * 0.22), fill=(0, 0, 0, 255))
    masque = Image.new("L", (S, S), 0)
    d = ImageDraw.Draw(masque)
    f = ImageFont.truetype(FONT, int(S * (0.36 if symbole else 0.46)))
    l, t, r, b = d.textbbox((0, 0), "n2k", font=f)
    x, y = (S - (r - l)) // 2 - l, int(S * (0.40 if symbole else 0.50)) - (b - t) // 2 - t
    d.text((x, y), "n2k", font=f, fill=255)
    if not symbole:
        im.paste(degrade(S, S), (0, 0), ImageChops.multiply(masque, im.getchannel("A")))
        return im
    # trois voies → une : de 0,22 S à 0,56 S, puis tout droit jusqu'à 0,78 S
    e = int(S * 0.035)
    ym, xj = int(S * 0.75), int(S * 0.56)
    for dy in (-int(S * 0.085), 0, int(S * 0.085)):
        d.line([(int(S * 0.22), ym + dy), (xj, ym)], fill=255, width=e, joint="curve")
    d.line([(xj, ym), (int(S * 0.78), ym)], fill=255, width=e)
    for (cx, cy) in [(int(S * 0.22), ym - int(S * 0.085)), (int(S * 0.22), ym), (int(S * 0.22), ym + int(S * 0.085))]:
        d.ellipse((cx - e, cy - e, cx + e, cy + e), fill=255)
    d.polygon([(int(S * 0.78), ym - int(e * 1.6)), (int(S * 0.85), ym), (int(S * 0.78), ym + int(e * 1.6))], fill=255)
    im.paste(degrade(S, S), (0, 0), ImageChops.multiply(masque, im.getchannel("A")))
    return im

def ecrire_ico(chemin, imgs):
    """ICO à images PNG (une par taille) : en-tête, répertoire, puis les PNG."""
    import io, struct
    pngs = []
    for i in imgs:
        b = io.BytesIO(); i.save(b, "PNG", optimize=True); pngs.append(b.getvalue())
    off = 6 + 16 * len(imgs)
    out = struct.pack("<HHH", 0, 1, len(imgs))
    for i, p in zip(imgs, pngs):
        out += struct.pack("<BBBBHHII", i.width % 256, i.height % 256, 0, 0, 1, 32, len(p), off)
        off += len(p)
    with open(chemin, "wb") as f:
        f.write(out + b"".join(pngs))

def svg():
    """Le dessin de icone() en SVG, dans un carré de 100 unités."""
    from fontTools.ttLib import TTFont
    from fontTools.pens.svgPathPen import SVGPathPen
    from fontTools.pens.boundsPen import BoundsPen
    from fontTools.pens.transformPen import TransformPen
    f = TTFont(FONT); gs, cmap = f.getGlyphSet(), f.getBestCmap()
    def tracer(pen, k, x0, y0):
        x = 0
        for c in "n2k":
            g = gs[cmap[ord(c)]]
            g.draw(TransformPen(pen, (k, 0, 0, -k, x0 + x * k, y0)))
            x += g.width
    bp = BoundsPen(gs); k = 36 / f["head"].unitsPerEm
    tracer(bp, k, 0, 0); l, t, r, b = bp.bounds
    pen = SVGPathPen(gs, ntos=lambda v: ("%.1f" % v).rstrip("0").rstrip("."))
    tracer(pen, k, 50 - (l + r) / 2, 40 - (t + b) / 2)
    haut, bas = ("#%02x%02x%02x" % c for c in (OR_HAUT, OR_BAS))
    return ("<svg class='logo' viewBox='0 0 100 100' role='img' aria-label='n2k-mux'><title>n2k-mux</title>"
            "<linearGradient id='or' gradientUnits='userSpaceOnUse' x2='0' y2='100'>"
            f"<stop stop-color='{haut}'/><stop offset='1' stop-color='{bas}'/></linearGradient>"
            f"<rect width='100' height='100' rx='22'/><g fill='url(#or)'><path d='{pen.getCommands()}'/>"
            "<circle cx='22' cy='66.5' r='3.5'/><circle cx='22' cy='75' r='3.5'/><circle cx='22' cy='83.5' r='3.5'/>"
            "<path d='M78 69.4L85 75L78 80.6Z'/></g>"
            "<path d='M22 66.5L56 75L22 83.5M22 75H79' fill='none' stroke='url(#or)' stroke-width='3.5' stroke-linejoin='round'/></svg>")

if __name__ == "__main__":
    if sys.argv[1:] == ["--svg"]:
        print(svg()); sys.exit()
    # 16 px : le texte seul, plus grand (le symbole n'y est qu'une tache)
    im = icone()
    imgs = [icone(symbole=False).resize((16, 16), Image.LANCZOS)] + \
           [im.resize((n, n), Image.LANCZOS) for n in (32, 48)]
    ecrire_ico(sys.argv[1] if len(sys.argv) > 1 else "favicon.ico", imgs)
