// The night town. Same map, same baked moonlight and same wall pictures as the handheld version; here every face is solid, so each eye gets its own true view
// and tilting your head is free. Map cells are 25 cm; heights are in sixteenths of a metre. Plain OpenGL ES 3: this file knows nothing about headsets.
#pragma once
#include <GLES3/gl3.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>
#ifndef TLOG
#define TLOG(...) fprintf(stderr, __VA_ARGS__)
#endif

struct V3 { float x = 0, y = 0, z = 0; };
static inline V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
static inline V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
static inline V3 operator*(V3 a, float k) { return {a.x * k, a.y * k, a.z * k}; }
static inline float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static inline V3 cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
static inline float len(V3 a) { return std::sqrt(dot(a, a)); }
static inline V3 norm(V3 a) { float l = len(a); return l > 1e-6f ? a * (1 / l) : V3{0, 0, -1}; }
struct Q4 { float x = 0, y = 0, z = 0, w = 1; };
static inline Q4 operator*(Q4 a, Q4 b) { return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x, a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z}; }
static inline V3 rot(Q4 q, V3 v) { V3 u{q.x, q.y, q.z}; V3 t = cross(u, v) * 2; return v + t * q.w + cross(u, t); }
static inline Q4 yawQ(float a) { return {0, std::sin(a / 2), 0, std::cos(a / 2)}; }
struct M4 { float m[16]; };
static inline M4 mul(const M4& a, const M4& b) { M4 r; for (int c = 0; c < 4; c++) for (int i = 0; i < 4; i++) { float s = 0; for (int k = 0; k < 4; k++) s += a.m[k * 4 + i] * b.m[c * 4 + k]; r.m[c * 4 + i] = s; } return r; }
static inline M4 viewM(V3 p, Q4 q) { Q4 c{-q.x, -q.y, -q.z, q.w}; V3 X = rot(c, {1, 0, 0}), Y = rot(c, {0, 1, 0}), Z = rot(c, {0, 0, 1}); V3 t = rot(c, p) * -1.f; return {{X.x, X.y, X.z, 0, Y.x, Y.y, Y.z, 0, Z.x, Z.y, Z.z, 0, t.x, t.y, t.z, 1}}; }
static inline M4 projM(float l, float r, float u, float d, float n, float f) { float L = std::tan(l), R = std::tan(r), U = std::tan(u), D = std::tan(d); M4 m{}; m.m[0] = 2 / (R - L); m.m[5] = 2 / (U - D); m.m[8] = (R + L) / (R - L); m.m[9] = (U + D) / (U - D); m.m[10] = -(f + n) / (f - n); m.m[11] = -1; m.m[14] = -2 * f * n / (f - n); return m; }

struct Eye { M4 view, proj; V3 pos; Q4 q; };
#pragma pack(push, 1)
struct Cell { uint8_t h, lo, hi, mat; uint16_t col, scol; };
struct Vtx { uint16_t x, y, z; uint8_t face, mat; };          // face: which way (0..5), plus 8 for the floating slabs
struct Vox { int8_t x, y, z; uint8_t face; uint8_t c[4]; };
#pragma pack(pop)
struct Inst { float x, y, z, a, k; };

class Town {
public:
    static constexpr int N = 1024, C = 64, G = N / C;
    std::vector<Cell> W;
    const Cell& at(int x, int y) const { x = std::clamp(x, 0, N - 1); y = std::clamp(y, 0, N - 1); return W[y * N + x]; }
    // metres <-> map. Map y runs along +z in the headset's world
    static float mx(float m) { return m * 4; }
    static float mz(float m) { return m * 16; }
    float top(float X, float Z) const { const Cell& c = at((int)std::floor(X * 4), (int)std::floor(Z * 4)); return std::max(c.h, c.hi) / 16.f; }
    // what holds you up here if your feet are at Y
    float ground(float X, float Y, float Z) const { const Cell& c = at((int)std::floor(X * 4), (int)std::floor(Z * 4)); if (c.hi && Y * 16 >= c.hi - 10) return c.hi / 16.f; return c.h / 16.f; }
    bool solid(V3 p) const { const Cell& c = at((int)std::floor(p.x * 4), (int)std::floor(p.z * 4)); float z = p.y * 16; return z < c.h || (c.hi && z > c.lo && z < c.hi); }

    int quads = 0, drawnTris = 0, drawnChunks = 0;
    struct Tree { V3 p; };
    std::vector<Inst> lanterns, guards; std::vector<V3> petals; float time = 0;
    float vignette = 0;

    bool load(const std::function<std::vector<uint8_t>(const char*)>& file) {
        auto t = file("town.bin"), w = file("walls.bin"), s = file("slices.raw"), l = file("stacks.txt");
        if (t.size() < sizeof(Cell) * N * N || w.size() < 16 * 64 * 64 * 4 || s.size() < 576 * 180 * 4) { TLOG("art missing %zu %zu %zu\n", t.size(), w.size(), s.size()); return false; }
        W.resize(N * N); memcpy(W.data(), t.data(), sizeof(Cell) * N * N);
        std::string txt(l.begin(), l.end()); const char* p = txt.c_str(); int k, x, y, z, n;
        while (sscanf(p, "%d %d %d %d%n", &k, &x, &y, &z, &n) == 4) { lanterns.push_back({(x + .5f) / 4, z / 16.f, (y + .5f) / 4, 0, 1}); p += n; }
        shaders(); textures(w); mesh(); models(s); sky();
        return true;
    }
    void draw(const Eye& e, const V3& head, const V3& look);
    void drawModel(int m, const std::vector<Inst>& v, const Eye& e, const Q4* tilt = nullptr, float scale = 1);
    void ribbon(const Eye& e, const std::vector<V3>& pts, float width, const float rgba[4]);
    void ring(const Eye& e, V3 p, float r, const float rgb[3]);
    void stepWorld(float dt, V3 head);
    // the sides close in a little while you move fast, which keeps your stomach out of it
    void shade(float k) { glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA); glDisable(GL_DEPTH_TEST); glDisable(GL_CULL_FACE); glUseProgram(qprog); glUniform1f(glGetUniformLocation(qprog, "k"), k); glBindVertexArray(empty); glDrawArrays(GL_TRIANGLES, 0, 3); glEnable(GL_DEPTH_TEST); glEnable(GL_CULL_FACE); glDisable(GL_BLEND); glBindVertexArray(0); }
    int handModel = 10;

private:
    struct Chunk { uint32_t first[7]; float z1; };
    std::vector<Chunk> chunks; GLuint vao = 0, vbo = 0, ibo = 0, prog = 0, vprog = 0, sprog = 0, pprog = 0, lprog = 0, qprog = 0, gprog = 0, texB = 0, texS = 0, texW = 0, vvao = 0, vvbo = 0, vibo = 0, ivbo = 0, empty = 0, starV = 0, starB = 0, petV = 0, petB = 0, lineV = 0, lineB = 0;
    struct Range { uint32_t first, count; }; std::vector<Range> mods; uint32_t rnd = 77;
    float rf() { rnd = rnd * 1664525u + 1013904223u; return (rnd >> 8) / 16777216.f; }
    static GLuint sh(GLenum t, const char* s) { GLuint o = glCreateShader(t); std::string a = std::string("#version 300 es\nprecision highp float;\nprecision highp int;\nprecision highp sampler2DArray;\n") + s; const char* c = a.c_str(); glShaderSource(o, 1, &c, nullptr); glCompileShader(o); GLint ok = 0; glGetShaderiv(o, GL_COMPILE_STATUS, &ok); if (!ok) { char b[1500]; glGetShaderInfoLog(o, 1500, nullptr, b); TLOG("shader: %s\n", b); } return o; }
    static GLuint pg(const char* v, const char* f) { GLuint p = glCreateProgram(); glAttachShader(p, sh(GL_VERTEX_SHADER, v)); glAttachShader(p, sh(GL_FRAGMENT_SHADER, f)); glLinkProgram(p); GLint ok = 0; glGetProgramiv(p, GL_LINK_STATUS, &ok); if (!ok) { char b[1500]; glGetProgramInfoLog(p, 1500, nullptr, b); TLOG("link: %s\n", b); } return p; }
    static void um(GLuint p, const char* n, const M4& m) { glUniformMatrix4fv(glGetUniformLocation(p, n), 1, GL_FALSE, m.m); }
    static void u3(GLuint p, const char* n, V3 v) { glUniform3f(glGetUniformLocation(p, n), v.x, v.y, v.z); }
    static void u1(GLuint p, const char* n, float v) { glUniform1f(glGetUniformLocation(p, n), v); }
    static void ui(GLuint p, const char* n, int v) { glUniform1i(glGetUniformLocation(p, n), v); }
    void shaders(); void textures(const std::vector<uint8_t>& w); void mesh(); void models(const std::vector<uint8_t>& s); void sky();
};

// everything fades into this, and the sky meets it at the horizon. Colours are as you'd see them; the last step turns them into light for the headset
#define NIGHT "const vec3 FOG=vec3(.055,.086,.165); const vec3 MOON=vec3(-.5605,.7052,-.4340);\n vec3 finish(vec3 c,vec2 s){ c+=(fract(sin(dot(s,vec2(12.98,78.23)))*43758.5)-.5)/255.; return pow(max(c,0.),vec3(2.2)); }\n"

inline void Town::shaders() {
    prog = pg(R"(layout(location=0) in uvec3 P; layout(location=1) in uvec2 F; uniform mat4 VP; out vec3 p; flat out uint face; flat out uint mat;
void main(){ p=vec3(P); face=F.x; mat=F.y; gl_Position=VP*vec4(p.x*.25,p.z*.0625,p.y*.25,1.); })",
        NIGHT R"(in vec3 p; flat in uint face; flat in uint mat; uniform sampler2D base; uniform sampler2D slab; uniform sampler2DArray walls; uniform vec3 eye; uniform float time; out vec4 o;
// blocky up close, but the edges between blocks stay smooth, so nothing crawls when your head moves
vec3 blocks(sampler2D t,vec2 q){ vec2 uv=q/1024.; vec2 dx=dFdx(uv),dy=dFdy(uv); vec2 f=max(fwidth(q),1e-4); vec2 s=floor(q+.5); q=s+clamp((q-s)/f,-.5,.5); return textureGrad(t,q/1024.,dx,dy).rgb; }
vec3 pic(vec2 q,float m){ vec2 uv=q/64.; vec2 dx=dFdx(uv),dy=dFdy(uv); vec2 f=max(fwidth(q),1e-4); vec2 s=floor(q+.5); q=s+clamp((q-s)/f,-.5,.5); return textureGrad(walls,vec3(q/64.,m),dx,dy).rgb; }
void main(){ uint d=face&7u; bool sl=face>=8u; vec2 n=d==2u?vec2(1.,0.):d==3u?vec2(-1.,0.):d==4u?vec2(0.,1.):d==5u?vec2(0.,-1.):vec2(0.); vec2 q=p.xy-n*.5; vec3 c;
  vec3 w=vec3(p.x*.25,p.z*.0625,p.y*.25); vec3 v=w-eye; float t=length(v);
  if(!sl&&mat>0u&&d>1u) c=pic(vec2((d<4u?p.y:p.x)*4.,p.z),float(mat))*(d<4u?.67:1.);
  else { c=sl?blocks(slab,q):blocks(base,q); c*=d==0u?1.:d==1u?.36:sl?(d<4u?.48:.75):(d<4u?.6:.84); }
  if(!sl&&d==0u&&p.z<1.5){ vec2 g=p.xy; float wv=smoothstep(80.,12.,t); vec2 W1=vec2(0.); for(int i=0;i<6;i++){ float a=float(i)*2.4+.7; vec2 k=vec2(cos(a),sin(a)); float fq=1.1+float(i)*.83; W1+=k*cos(dot(g,k)*fq+time*(1.1+float(i)*.31)+float(i)*4.)*.026; } vec3 nn=normalize(vec3(W1.x*wv,1.,W1.y*wv)); vec3 r=reflect(v/t,nn); float m=max(0.,dot(r,MOON)); c=c*.8+vec3(.75,.8,.9)*(pow(m,260.)*1.2*smoothstep(60.,18.,t)+pow(m,24.)*.14)+FOG*.5*pow(1.-max(0.,-v.y/t),3.); }
  float f=clamp(t/125.,0.,1.); f*=f; o=vec4(finish(mix(c,FOG,f),gl_FragCoord.xy),1.); })");
    vprog = pg(R"(layout(location=0) in ivec3 P; layout(location=1) in uint F; layout(location=2) in vec4 C; layout(location=3) in vec4 I; layout(location=4) in float K; uniform mat4 VP; uniform vec4 tilt; uniform float scale; out vec4 c; out vec3 w; flat out vec3 nn;
vec3 r(vec4 q,vec3 v){ vec3 t=2.*cross(q.xyz,v); return v+t*q.w+cross(q.xyz,t); }
void main(){ vec3 n=F==0u?vec3(0.,1.,0.):F==1u?vec3(0.,-1.,0.):F==2u?vec3(1.,0.,0.):F==3u?vec3(-1.,0.,0.):F==4u?vec3(0.,0.,1.):vec3(0.,0.,-1.); vec3 q=vec3(float(P.x),float(P.z),float(P.y))*.0625*scale; float a=cos(I.w),s=sin(I.w); q=r(tilt,q); n=r(tilt,n); q=vec3(q.x*a-q.z*s,q.y,q.x*s+q.z*a); nn=vec3(n.x*a-n.z*s,n.y,n.x*s+n.z*a); w=q+I.xyz; c=vec4(C.rgb*K,C.a); gl_Position=VP*vec4(w,1.); })",
        NIGHT R"(in vec4 c; in vec3 w; flat in vec3 nn; uniform vec3 eye; out vec4 o; void main(){ float t=length(w-eye); vec3 k; if(c.a<.75) k=c.rgb*1.25; else { float l=max(0.,dot(nn,MOON)); k=c.rgb*(vec3(.48,.54,.78)*(.75+.25*nn.y)+vec3(.55,.62,.78)*l); } float f=clamp(t/125.,0.,1.); o=vec4(finish(mix(k,FOG,f*f),gl_FragCoord.xy),1.); })");
    sprog = pg("uniform mat4 IVP; out vec4 d; void main(){ vec2 p=vec2(float((gl_VertexID&1)<<2)-1.,float((gl_VertexID&2)<<1)-1.); d=IVP*vec4(p,1.,1.); gl_Position=vec4(p,.99999,1.); }",
        NIGHT R"(in vec4 d; uniform vec3 eye; out vec4 o; float h(vec2 p){ return fract(sin(dot(p,vec2(12.98,78.23)))*43758.5); } float n(vec2 p){ vec2 i=floor(p),f=fract(p); f=f*f*(3.-2.*f); return mix(mix(h(i),h(i+vec2(1.,0.)),f.x),mix(h(i+vec2(0.,1.)),h(i+vec2(1.,1.)),f.x),f.y); }
void main(){ vec3 r=normalize(d.xyz/d.w-eye); float y=clamp(r.y*1.5,0.,1.); vec3 s=mix(FOG,vec3(.020,.028,.075),sqrt(y)); float a=acos(clamp(dot(r,MOON),-1.,1.)); vec3 X=normalize(cross(MOON,vec3(0.,1.,0.))),Y=cross(X,MOON); vec2 q=vec2(dot(r,X),dot(r,Y))/.045;
  float cl=n(r.xz/(abs(r.y)+.18)*2.2)*.6+n(r.xz/(abs(r.y)+.18)*5.)*.4; float cv=smoothstep(.52,.85,cl)*smoothstep(.02,.25,r.y); s+=vec3(.20,.24,.33)*exp(-a*6.)*.8+vec3(.10,.12,.17)*exp(-a*1.7)*(.35+cv); s=mix(s,s*.8+vec3(.035,.045,.075),cv*.6);
  float e=fwidth(length(q)); float disc=1.-smoothstep(1.-e,1.+e,length(q)); vec3 m=vec3(.96,.93,.82)*(.80+.20*sqrt(max(0.,1.-dot(q,q)))-.20*smoothstep(.45,.75,n(q*2.3+4.))-.07*n(q*7.)); s=mix(s,m,disc*(1.-cv*.35)); o=vec4(finish(s,gl_FragCoord.xy),1.); })");
    pprog = pg(R"(layout(location=0) in vec4 S; uniform mat4 VP; uniform vec3 eye; uniform float time; uniform float px; out float k; void main(){ gl_Position=VP*vec4(eye+S.xyz*400.,1.); gl_Position.z=gl_Position.w*.99998; k=S.w*(.75+.25*sin(time*(1.+fract(S.w*91.)*3.)+S.x*50.))*smoothstep(.03,.22,S.y); gl_PointSize=px*(1.6+S.w*1.6); })",
        NIGHT "in float k; out vec4 o; void main(){ float d=length(gl_PointCoord-.5)*2.; o=vec4(pow(vec3(.80,.86,1.)*k,vec3(2.2))*smoothstep(1.,.2,d),1.); }");
    // petals, and the halo round each lantern: small cards that always face you
    gprog = pg(R"(layout(location=0) in vec4 I; uniform mat4 VP; uniform vec3 R; uniform vec3 U; uniform float time; uniform int kind; out vec2 u; out float seed; void main(){ u=vec2(float(gl_VertexID&1),float(gl_VertexID>>1))*2.-1.; seed=fract(I.x*7.3+I.z*3.1); vec3 X=R,Y=U; float s=I.w; if(kind==1){ float a=time*(1.+seed*2.)+seed*40.; X=normalize(vec3(cos(a),sin(a*1.3)*.7,sin(a))); Y=normalize(cross(X,vec3(sin(a*.7),.6,cos(a*.9)))); } vec3 w=I.xyz+(X*u.x+Y*u.y)*s; gl_Position=VP*vec4(w,1.); })",
        NIGHT R"(in vec2 u; in float seed; uniform int kind; uniform float time; out vec4 o; void main(){ if(kind==1){ if(dot(u*vec2(1.,1.5),u*vec2(1.,1.5))>1.) discard; o=vec4(pow(mix(vec3(.62,.42,.55),vec3(.80,.62,.72),seed),vec3(2.2)),1.); } else { float d=length(u); float f=.9+.1*sin(time*7.+seed*50.)*sin(time*11.+seed*9.); o=vec4(vec3(1.,.42,.12)*pow(max(0.,1.-d),2.6)*.42*f,1.); } })");
    lprog = pg("layout(location=0) in vec3 P; uniform mat4 VP; void main(){ gl_Position=VP*vec4(P,1.); }", NIGHT "uniform vec4 col; out vec4 o; void main(){ o=vec4(pow(col.rgb,vec3(2.2)),col.a); }");
    qprog = pg("out vec2 u; void main(){ u=vec2(float((gl_VertexID&1)<<2)-1.,float((gl_VertexID&2)<<1)-1.); gl_Position=vec4(u,0.,1.); }", "in vec2 u; uniform float k; out vec4 o; void main(){ float r=length(u*vec2(1.,.95)); o=vec4(0.,0.,0.,smoothstep(1.15-k*.75,1.25-k*.55,r)*min(1.,k*2.)); }");
}

inline void Town::textures(const std::vector<uint8_t>& w) {
    auto up = [&](GLuint& t, bool slab) { std::vector<uint8_t> px(N * N * 4); for (int i = 0; i < N * N; i++) { uint16_t c = slab ? W[i].scol : W[i].col; px[i * 4] = (c >> 11) * 255 / 31; px[i * 4 + 1] = ((c >> 5) & 63) * 255 / 63; px[i * 4 + 2] = (c & 31) * 255 / 31; px[i * 4 + 3] = 255; }
        // where there is no slab, borrow a neighbour's colour, so its edge does not go dark in the distance
        if (slab) for (int pass = 0; pass < 6; pass++) { auto q = px; for (int y = 1; y < N - 1; y++) for (int x = 1; x < N - 1; x++) { int i = y * N + x; if (px[i * 4] | px[i * 4 + 1] | px[i * 4 + 2]) continue; for (int d : {-1, 1, -N, N}) if (px[(i + d) * 4] | px[(i + d) * 4 + 1] | px[(i + d) * 4 + 2]) { memcpy(&q[i * 4], &px[(i + d) * 4], 3); break; } } px = q; }
        glGenTextures(1, &t); glBindTexture(GL_TEXTURE_2D, t); glTexStorage2D(GL_TEXTURE_2D, 11, GL_RGBA8, N, N); glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, N, N, GL_RGBA, GL_UNSIGNED_BYTE, px.data()); glGenerateMipmap(GL_TEXTURE_2D); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR); glTexParameterf(GL_TEXTURE_2D, 0x84FE, 4.f); };
    up(texB, false); up(texS, true);
    glGenTextures(1, &texW); glBindTexture(GL_TEXTURE_2D_ARRAY, texW); glTexStorage3D(GL_TEXTURE_2D_ARRAY, 7, GL_RGBA8, 64, 64, 16); glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, 0, 64, 64, 16, GL_RGBA, GL_UNSIGNED_BYTE, w.data()); glGenerateMipmap(GL_TEXTURE_2D_ARRAY); glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR); glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR); glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_REPEAT); glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_REPEAT); glTexParameterf(GL_TEXTURE_2D_ARRAY, 0x84FE, 4.f);
}

inline void Town::mesh() {
    std::vector<Vtx> V; std::vector<uint32_t> I; chunks.resize(G * G);
    auto quad = [&](Vtx a, Vtx b, Vtx c, Vtx d) { uint32_t n = V.size(); V.push_back(a); V.push_back(b); V.push_back(c); V.push_back(d); for (uint32_t k : {0u, 1u, 2u, 0u, 2u, 3u}) I.push_back(n + k); quads++; };
    // flat faces: join equal cells into the biggest rectangles going
    auto flats = [&](int cx, int cy, int face, const std::function<int(int, int)>& key) { static int K[C][C]; for (int y = 0; y < C; y++) for (int x = 0; x < C; x++) K[y][x] = key(cx * C + x, cy * C + y);
        for (int y = 0; y < C; y++) for (int x = 0; x < C;) { int k = K[y][x]; if (k < 0) { x++; continue; } int w = 1; while (x + w < C && K[y][x + w] == k) w++; int h = 1; for (; y + h < C; h++) { bool ok = true; for (int i = 0; i < w && ok; i++) ok = K[y + h][x + i] == k; if (!ok) break; } for (int j = 0; j < h; j++) for (int i = 0; i < w; i++) K[y + j][x + i] = -1;
            uint16_t X0 = cx * C + x, X1 = X0 + w, Y0 = cy * C + y, Y1 = Y0 + h, z = k; uint8_t f = face; Vtx a{X0, Y0, z, f, 0}, b{X1, Y0, z, f, 0}, c{X1, Y1, z, f, 0}, d{X0, Y1, z, f, 0}; if ((face & 7) == 0) quad(a, d, c, b); else quad(a, b, c, d); x += w; } };
    // upright faces between a cell and its neighbour, joined along the wall
    auto sides = [&](int cx, int cy, int dir, int slab) { int dx = dir == 2 ? 1 : dir == 3 ? -1 : 0, dy = dir == 4 ? 1 : dir == 5 ? -1 : 0; for (int r = 0; r < C; r++) { int64_t run = -1; int from = 0; for (int s = 0; s <= C; s++) { int64_t k = -1; if (s < C) { int x = cx * C + (dx ? r : s), y = cy * C + (dx ? s : r); const Cell& c = at(x, y); bool edge = x + dx < 0 || y + dy < 0 || x + dx >= N || y + dy >= N; const Cell& n = at(x + dx, y + dy);
                if (!edge) { if (!slab) { if (c.h > n.h) k = c.h | n.h << 8 | (c.h - n.h >= 6 ? c.mat : 0) << 16; } else if (c.hi) { bool meet = n.hi && n.lo < c.hi && n.hi > c.lo; int z1 = c.hi, z0 = std::max(c.lo, n.h); if (slab == 1) { if (meet) z0 = std::max(z0, (int)n.hi); } else { z1 = meet ? std::min<int>(n.lo, c.hi) : 0; } if (z1 > z0) k = z1 | z0 << 8; } } }
                if (k != run) { if (run >= 0) { uint16_t z1 = run & 255, z0 = run >> 8 & 255; uint8_t m = run >> 16, f = dir | (slab ? 8 : 0); int A = from, B = s; uint16_t p = (dx ? cx * C + r + (dx > 0) : cy * C + r + (dy > 0)), a0 = (dx ? cy : cx) * C + A, a1 = (dx ? cy : cx) * C + B; Vtx a, b, c, d; if (dx) { a = {p, a0, z0, f, m}; b = {p, a1, z0, f, m}; c = {p, a1, z1, f, m}; d = {p, a0, z1, f, m}; } else { a = {a0, p, z0, f, m}; b = {a1, p, z0, f, m}; c = {a1, p, z1, f, m}; d = {a0, p, z1, f, m}; }
                        // map y is world z, so which way round a face winds depends on its direction
                        if (dir == 2 || dir == 5) quad(a, d, c, b); else quad(a, b, c, d); } run = k; from = s; } } } };
    for (int cy = 0; cy < G; cy++) for (int cx = 0; cx < G; cx++) { Chunk& c = chunks[cy * G + cx]; int hi = 0; for (int y = 0; y < C; y++) for (int x = 0; x < C; x++) { const Cell& q = at(cx * C + x, cy * C + y); hi = std::max(hi, (int)std::max(q.h, q.hi)); } c.z1 = hi / 16.f; for (int d = 0; d < 6; d++) { c.first[d] = I.size(); if (d == 0) { flats(cx, cy, 0, [&](int x, int y) { return (int)at(x, y).h; }); flats(cx, cy, 8, [&](int x, int y) { return at(x, y).hi ? (int)at(x, y).hi : -1; }); } else if (d == 1) flats(cx, cy, 9, [&](int x, int y) { return at(x, y).hi && at(x, y).lo > at(x, y).h ? (int)at(x, y).lo : -1; }); else { sides(cx, cy, d, 0); sides(cx, cy, d, 1); sides(cx, cy, d, 2); } } c.first[6] = I.size(); }
    glGenVertexArrays(1, &vao); glBindVertexArray(vao); glGenBuffers(1, &vbo); glBindBuffer(GL_ARRAY_BUFFER, vbo); glBufferData(GL_ARRAY_BUFFER, V.size() * sizeof(Vtx), V.data(), GL_STATIC_DRAW); glGenBuffers(1, &ibo); glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo); glBufferData(GL_ELEMENT_ARRAY_BUFFER, I.size() * 4, I.data(), GL_STATIC_DRAW); glEnableVertexAttribArray(0); glVertexAttribIPointer(0, 3, GL_UNSIGNED_SHORT, sizeof(Vtx), 0); glEnableVertexAttribArray(1); glVertexAttribIPointer(1, 2, GL_UNSIGNED_BYTE, sizeof(Vtx), (void*)6); glBindVertexArray(0);
}

inline void Town::models(const std::vector<uint8_t>& s) {
    // the same slices as the handheld, but given sides: seen from eye level a slice on its own is edge-on, and vanishes
    std::vector<Vox> V; std::vector<uint32_t> I; auto build = [&](const std::function<uint32_t(int, int, int)>& g, int W_, int H_) { Range r{(uint32_t)I.size(), 0}; const int D[6][3] = {{0, 0, 1}, {0, 0, -1}, {1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}}; for (int z = 0; z < H_; z++) for (int y = 0; y < W_; y++) for (int x = 0; x < W_; x++) { uint32_t c = g(x, y, z); if (!c) continue; for (int f = 0; f < 6; f++) { int X = x + D[f][0], Y = y + D[f][1], Z = z + D[f][2]; if (X >= 0 && Y >= 0 && Z >= 0 && X < W_ && Y < W_ && Z < H_ && g(X, Y, Z)) continue; uint32_t n = V.size(); int o = W_ / 2; for (int k = 0; k < 4; k++) { int a = k == 1 || k == 2, b = k >= 2; int px, py, pz; if (f < 2) { px = a; py = b; pz = f == 0; } else if (f < 4) { px = f == 2; py = a; pz = b; } else { px = a; py = f == 4; pz = b; } Vox v{(int8_t)(x + px - o), (int8_t)(y + py - o), (int8_t)(z + pz), (uint8_t)f, {}}; memcpy(v.c, &c, 4); V.push_back(v); } bool flip = f == 0 || f == 2 || f == 5; if (flip) for (uint32_t k : {0u, 2u, 1u, 0u, 3u, 2u}) I.push_back(n + k); else for (uint32_t k : {0u, 1u, 2u, 0u, 2u, 3u}) I.push_back(n + k); } } r.count = I.size() - r.first; mods.push_back(r); };
    for (int m = 0; m < 10; m++) build([&](int x, int y, int z) -> uint32_t { const uint8_t* p = &s[((m * 18 + 1 + y) * 576 + z * 18 + 1 + x) * 4]; if (p[3] < 60) return 0; uint32_t c; memcpy(&c, p, 4); return c; }, 16, 32);
    // a gloved hand holding the hook: points along +z of the model, which the headset code turns to where you aim
    build([&](int x, int y, int z) -> uint32_t { int X = x - 8, Y = y - 8; auto c = [](int r, int g, int b) { return (uint32_t)(r | g << 8 | b << 16 | 255u << 24); }; if (z < 9 && std::abs(X * 2 + 1) < 7 && std::abs(Y * 2 + 1) < 7) return z < 5 ? c(38, 42, 62) : c(24, 26, 40); if (z == 4 && std::abs(X * 2 + 1) < 9 && std::abs(Y * 2 + 1) < 9) return c(150, 34, 26); if (z >= 9 && z < 15 && std::abs(X * 2 + 1) < 2 && std::abs(Y * 2 + 1) < 2) return c(120, 130, 150); if (z >= 11 && z < 13 && (std::abs(X * 2 + 1) < 7) && std::abs(Y * 2 + 1) < 2) return c(150, 160, 180); return 0; }, 16, 16);
    glGenVertexArrays(1, &vvao); glBindVertexArray(vvao); glGenBuffers(1, &vvbo); glBindBuffer(GL_ARRAY_BUFFER, vvbo); glBufferData(GL_ARRAY_BUFFER, V.size() * sizeof(Vox), V.data(), GL_STATIC_DRAW); glGenBuffers(1, &vibo); glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, vibo); glBufferData(GL_ELEMENT_ARRAY_BUFFER, I.size() * 4, I.data(), GL_STATIC_DRAW); glEnableVertexAttribArray(0); glVertexAttribIPointer(0, 3, GL_BYTE, sizeof(Vox), 0); glEnableVertexAttribArray(1); glVertexAttribIPointer(1, 1, GL_UNSIGNED_BYTE, sizeof(Vox), (void*)3); glEnableVertexAttribArray(2); glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(Vox), (void*)4);
    glGenBuffers(1, &ivbo); glBindBuffer(GL_ARRAY_BUFFER, ivbo); glEnableVertexAttribArray(3); glVertexAttribPointer(3, 4, GL_FLOAT, GL_FALSE, sizeof(Inst), 0); glVertexAttribDivisor(3, 1); glEnableVertexAttribArray(4); glVertexAttribPointer(4, 1, GL_FLOAT, GL_FALSE, sizeof(Inst), (void*)16); glVertexAttribDivisor(4, 1); glBindVertexArray(0);
    for (int i = 0; i < 90; i++) for (int t = 0; t < 80; t++) { float x = 128 + (rf() - .5f) * 170, z = 128 + (rf() - .5f) * 170; const Cell& c = at(x * 4, z * 4); if (c.h >= 3 && c.h < 9 && !c.hi) { guards.push_back({x, c.h / 16.f, z, rf() * 6.28f, .95f}); break; } }
}

inline void Town::sky() {
    glGenVertexArrays(1, &empty); std::vector<float> s; for (int i = 0; i < 1100; i++) { float y = rf(), a = rf() * 6.2832f, r = std::sqrt(1 - y * y), b = std::pow(rf(), 4.f) * .8f + .2f; s.insert(s.end(), {r * std::cos(a), y, r * std::sin(a), b}); }
    glGenVertexArrays(1, &starV); glBindVertexArray(starV); glGenBuffers(1, &starB); glBindBuffer(GL_ARRAY_BUFFER, starB); glBufferData(GL_ARRAY_BUFFER, s.size() * 4, s.data(), GL_STATIC_DRAW); glEnableVertexAttribArray(0); glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 16, 0);
    glGenVertexArrays(1, &petV); glBindVertexArray(petV); glGenBuffers(1, &petB); glBindBuffer(GL_ARRAY_BUFFER, petB); glEnableVertexAttribArray(0); glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 16, 0); glVertexAttribDivisor(0, 1);
    glGenVertexArrays(1, &lineV); glBindVertexArray(lineV); glGenBuffers(1, &lineB); glBindBuffer(GL_ARRAY_BUFFER, lineB); glEnableVertexAttribArray(0); glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 12, 0); glBindVertexArray(0);
    for (int i = 0; i < 260; i++) petals.push_back({(rf() - .5f) * 28, rf() * 14 - 5, (rf() - .5f) * 28});
}

inline void Town::stepWorld(float dt, V3 head) {
    time += dt; for (auto& g : guards) { float x = g.x + std::cos(g.a) * 1.15f * dt, z = g.z + std::sin(g.a) * 1.15f * dt; const Cell& c = at((x + std::cos(g.a) * .4f) * 4, (z + std::sin(g.a) * .4f) * 4); if (c.h >= 3 && c.h < 10 && (!c.hi || c.lo > 34)) { g.x = x; g.z = z; g.y = ground(x, g.y, z); } else g.a += dt * 2.6f; }
    // petals drift past wherever you are: when one leaves the box round you it comes back in the other side
    for (auto& p : petals) { p.y -= dt * .45f; p.x += dt * (.55f + .3f * std::sin(time * .7f + p.z)); p.z += dt * .25f * std::sin(time * .9f + p.x * 2); auto wrap = [](float v, float c, float r) { while (v < c - r) v += 2 * r; while (v > c + r) v -= 2 * r; return v; }; p.x = wrap(p.x, head.x, 14); p.z = wrap(p.z, head.z, 14); p.y = wrap(p.y, head.y, 7); }
}

inline void Town::drawModel(int m, const std::vector<Inst>& v, const Eye& e, const Q4* tilt, float scale) {
    if (v.empty()) return; glUseProgram(vprog); um(vprog, "VP", mul(e.proj, e.view)); u3(vprog, "eye", e.pos); Q4 q = tilt ? *tilt : Q4{}; glUniform4f(glGetUniformLocation(vprog, "tilt"), q.x, q.y, q.z, q.w); u1(vprog, "scale", scale); glBindVertexArray(vvao); glBindBuffer(GL_ARRAY_BUFFER, ivbo); glBufferData(GL_ARRAY_BUFFER, v.size() * sizeof(Inst), v.data(), GL_STREAM_DRAW); glDrawElementsInstanced(GL_TRIANGLES, mods[m].count, GL_UNSIGNED_INT, (void*)(size_t)(mods[m].first * 4), v.size()); drawnTris += mods[m].count / 3 * v.size();
}

inline void Town::ribbon(const Eye& e, const std::vector<V3>& p, float w, const float c[4]) {
    if (p.size() < 2) return; std::vector<V3> s; for (size_t i = 0; i < p.size(); i++) { V3 d = norm(p[std::min(i + 1, p.size() - 1)] - p[i ? i - 1 : 0]); V3 n = norm(cross(d, p[i] - e.pos)) * w; s.push_back(p[i] + n); s.push_back(p[i] - n); }
    glUseProgram(lprog); um(lprog, "VP", mul(e.proj, e.view)); glUniform4fv(glGetUniformLocation(lprog, "col"), 1, c); glDisable(GL_CULL_FACE); glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA); glBindVertexArray(lineV); glBindBuffer(GL_ARRAY_BUFFER, lineB); glBufferData(GL_ARRAY_BUFFER, s.size() * 12, s.data(), GL_STREAM_DRAW); glDrawArrays(GL_TRIANGLE_STRIP, 0, s.size()); glDisable(GL_BLEND); glEnable(GL_CULL_FACE);
}
inline void Town::ring(const Eye& e, V3 p, float r, const float c[3]) { std::vector<V3> s; for (int i = 0; i <= 40; i++) { float a = i * 6.2832f / 40; s.push_back({p.x + std::cos(a) * r, p.y + .06f, p.z + std::sin(a) * r}); } float k[4] = {c[0], c[1], c[2], .9f}; ribbon(e, s, .022f, k); }

inline void Town::draw(const Eye& e, const V3& head, const V3& look) {
    drawnTris = drawnChunks = 0; M4 VP = mul(e.proj, e.view); glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LEQUAL); glDepthMask(GL_TRUE); glEnable(GL_CULL_FACE); glCullFace(GL_BACK); glFrontFace(GL_CCW); glDisable(GL_BLEND);
    glUseProgram(prog); um(prog, "VP", VP); u3(prog, "eye", e.pos); u1(prog, "time", time); ui(prog, "base", 0); ui(prog, "slab", 1); ui(prog, "walls", 2); glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, texB); glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, texS); glActiveTexture(GL_TEXTURE2); glBindTexture(GL_TEXTURE_2D_ARRAY, texW); glActiveTexture(GL_TEXTURE0); glBindVertexArray(vao);
    // nearest streets first, so what they hide is never coloured in
    static std::vector<std::pair<float, int>> o; o.clear(); const float S = C / 4.f; for (int i = 0; i < G * G; i++) { float x0 = (i % G) * S, z0 = (i / G) * S; float dx = std::max({x0 - head.x, head.x - x0 - S, 0.f}), dz = std::max({z0 - head.z, head.z - z0 - S, 0.f}); float d = std::sqrt(dx * dx + dz * dz); if (d > 118) continue;
        bool out = false; for (int pl = 0; pl < 4 && !out; pl++) { float a[4]; for (int k = 0; k < 4; k++) a[k] = VP.m[k * 4 + 3] + (pl & 1 ? -1 : 1) * VP.m[k * 4 + (pl >> 1)]; out = a[0] * (a[0] > 0 ? x0 + S : x0) + a[1] * (a[1] > 0 ? chunks[i].z1 : 0) + a[2] * (a[2] > 0 ? z0 + S : z0) + a[3] < 0; } if (!out) o.push_back({d, i}); }
    std::sort(o.begin(), o.end()); for (auto& [d, i] : o) { const Chunk& c = chunks[i]; float x0 = (i % G) * S, z0 = (i / G) * S; bool see[6] = {true, d < 60, head.x > x0, head.x < x0 + S, head.z > z0, head.z < z0 + S}; for (int f = 0; f < 6;) { if (!see[f]) { f++; continue; } int g = f; while (g < 6 && see[g]) g++; uint32_t n = c.first[g] - c.first[f]; if (n) glDrawElements(GL_TRIANGLES, n, GL_UNSIGNED_INT, (void*)(size_t)(c.first[f] * 4)); drawnTris += n / 3; f = g; } drawnChunks++; }
    // whoever is in front of you and near enough to matter
    std::vector<Inst> near[5], halo; auto want = [&](const Inst& l, float R) { V3 d = V3{l.x, l.y + .8f, l.z} - head; float q = len(d); return q < R && (q < 4 || dot(d, look) > q * .35f); }; for (auto& l : lanterns) if (want(l, 55)) { near[0].push_back(l); } for (auto& g : guards) if (want(g, 70)) near[1 + (int)(time * 4 + g.k * 10 + g.x) % 4].push_back(g); for (int m = 0; m < 5; m++) drawModel(m, near[m], e);
    glDepthMask(GL_FALSE); glDisable(GL_CULL_FACE); // the sky, only where nothing else is
    { M4 v = e.view, inv; v.m[12] = v.m[13] = v.m[14] = 0; const M4& P = e.proj; M4 ip{}; ip.m[0] = 1 / P.m[0]; ip.m[5] = 1 / P.m[5]; ip.m[12] = P.m[8] / P.m[0]; ip.m[13] = P.m[9] / P.m[5]; ip.m[14] = -1; ip.m[11] = 1 / P.m[14]; ip.m[15] = P.m[10] / P.m[14]; for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++) inv.m[r * 4 + c] = v.m[c * 4 + r]; inv = mul(inv, ip); glUseProgram(sprog); um(sprog, "IVP", inv); u3(sprog, "eye", {0, 0, 0}); glBindVertexArray(empty); glDrawArrays(GL_TRIANGLES, 0, 3); }
    glEnable(GL_BLEND); glBlendFunc(GL_ONE, GL_ONE); glUseProgram(pprog); um(pprog, "VP", VP); u3(pprog, "eye", e.pos); u1(pprog, "time", time); GLint vp[4]; glGetIntegerv(GL_VIEWPORT, vp); u1(pprog, "px", vp[3] / 1200.f); glBindVertexArray(starV); glDrawArrays(GL_POINTS, 0, 1100);
    V3 R = rot(e.q, {1, 0, 0}), U = rot(e.q, {0, 1, 0}); glUseProgram(gprog); um(gprog, "VP", VP); u3(gprog, "R", R); u3(gprog, "U", U); u1(gprog, "time", time); glBindVertexArray(petV); glBindBuffer(GL_ARRAY_BUFFER, petB);
    std::vector<float> q; for (auto& l : lanterns) if (want(l, 90)) q.insert(q.end(), {l.x, l.y + 1.06f, l.z, .85f}); ui(gprog, "kind", 0); if (!q.empty()) { glBufferData(GL_ARRAY_BUFFER, q.size() * 4, q.data(), GL_STREAM_DRAW); glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, q.size() / 4); }
    glDisable(GL_BLEND); glDepthMask(GL_TRUE); q.clear(); for (auto& p : petals) q.insert(q.end(), {p.x, p.y, p.z, .022f}); ui(gprog, "kind", 1); glBufferData(GL_ARRAY_BUFFER, q.size() * 4, q.data(), GL_STREAM_DRAW); glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, petals.size());
    if (vignette > .01f) shade(vignette);
    glEnable(GL_CULL_FACE); glBindVertexArray(0);
}
