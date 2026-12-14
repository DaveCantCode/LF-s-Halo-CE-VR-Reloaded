#pragma once
#include "Maths/Vectors.h"
#include "Maths/Matrices.h"
#include <vector>
#include <d3d9.h>


class InGameRenderer
{
public:
	// Debug API functions
	void DrawLine2D(const struct Vector2& start, const struct Vector2& end, D3DCOLOR color);
	void DrawInvertedShape2D (const struct Vector2& centre, const struct Vector2& innerSize, const struct Vector2& size, int sides, float radius, D3DCOLOR color);
	void DrawLine3D(const struct Vector3& start, const struct Vector3& end, D3DCOLOR color, bool bRespectDepth = true, float thickness = 0.05f);
	void DrawPolygon(const struct Vector3& centre, const struct Vector3& facing, const struct Vector3& upVector, int sides, float radius, D3DCOLOR color, bool bRespectDepth = true, float angleAmount = 1.0f);
	void DrawCoordinate(const struct Vector3& pos, const class Matrix3& rot, float size = 0.05f, bool bRespectDepth = true);
	void DrawRenderTarget(struct IDirect3DTexture9* renderTarget, const struct Vector3& pos, const class Matrix3& rot, const struct Vector2& size, bool bRespectDepth = true, bool bRespectStencil = false);

	// Solid triangles in world space (a triangle list, 3 vertices per triangle). Drawn last, on top of the game
	// (like the other markers), but sorted against each other: opaque meshes first, then see-through ones.
	struct MeshVertex
	{
		float x, y, z;
		DWORD color;
	};
	void DrawMesh(std::vector<MeshVertex>&& triangles, bool bTranslucent);

	// Same, painted with a texture (multiplied by the vertex colour; the texture's alpha is ignored). The texture
	// is AddRef'd until the frame is done, so it may be released by its owner in the meantime.
	struct TexturedMeshVertex
	{
		float x, y, z;
		DWORD color;
		float u, v;
	};
	void DrawTexturedMesh(std::vector<TexturedMeshVertex>&& triangles, struct IDirect3DTexture9* texture, bool bTranslucent);
	// Glowing parts (Covenant plasma, needles): texture x vertex colour added on top of what's behind
	void DrawAdditiveMesh(std::vector<TexturedMeshVertex>&& triangles, struct IDirect3DTexture9* texture);
	// Halo's "meter" gauges (plasma weapon heat): the texture's alpha says at what level each pixel lights up. Added
	// on top like a glow, only where alpha < level (bFill) or alpha >= level (the unlit background).
	void DrawMeterMesh(std::vector<TexturedMeshVertex>&& triangles, struct IDirect3DTexture9* texture, unsigned char level, bool bFill);

	// Things that ride along with you (holsters, pouches, a gun in your hand) are worked out in the input update,
	// before Halo has moved the camera for this frame and before this frame's headset/controller poses arrive.
	// Meshes queued between BeginMeshAnchor and EndMeshAnchor remember what they hang off (an anchor ID and its
	// world transform at that moment); ReanchorMeshes, called once the frame's poses and camera are final, moves
	// them to where that anchor is now. getAnchor returns false if an anchor can't be worked out (mesh left as is).
	void BeginMeshAnchor(int anchor, const Matrix4& worldTransform);
	void EndMeshAnchor();
	void ReanchorMeshes(bool (*getAnchor)(int anchor, Matrix4& outWorldTransform));

	// Core functions
	void ExtractMatrices(struct Renderer* playerRenderer);
	void Render(struct IDirect3DDevice9* pDevice);
	void PostRender();

	void ClearRenderTargets();
protected:

	void Draw2DLines(struct IDirect3DDevice9* pDevice);
	void Draw2DPolygons(struct IDirect3DDevice9* pDevice);
	void Draw3DLines(struct IDirect3DDevice9* pDevice);
	void DrawRenderTargets(struct IDirect3DDevice9* pDevice);
	void DrawPolygons(struct IDirect3DDevice9* pDevice);
	void DrawMeshes(struct IDirect3DDevice9* pDevice);

	static constexpr int MAX_LINES = 32;

	struct VertexData2D
	{
		float x, y, z, rhw;
		DWORD color;
	};

	struct VertexData3D
	{
		float x, y, z;
		DWORD color;
	};

	struct VertexDataTex
	{
		float x, y, z;
		float u, v;
	};

	struct RenderTarget
	{
		Vector3 pos;
		Matrix3 rot;
		Vector2 size;
		struct IDirect3DTexture9* texture;
		bool bRespectDepth;
		bool bRespectStencil;
	};

	struct Polygon
	{
		bool bIsStencil;
		std::vector<VertexData3D> vertices;
	};

	struct Polygon2D
	{
		std::vector<VertexData2D> vertices;
	};

	VertexData2D vertices2D[MAX_LINES];
	VertexData3D vertices3D[MAX_LINES];
	int vertex2DCount = 0;
	int vertex3DCount = 0;

	std::vector<VertexData2D> lines2D;
	std::vector<Polygon2D> polygons2D;
	std::vector<VertexData3D> lines3D;
	std::vector<VertexData3D> depthLines3D;
	std::vector<RenderTarget> renderTargets;
	std::vector<Polygon> polygons;
	std::vector<Polygon> depthPolygons;
	std::vector<std::vector<MeshVertex>> opaqueMeshes;
	std::vector<std::vector<MeshVertex>> translucentMeshes;
	struct MeshAnchor
	{
		int id = 0; // 0 = fixed in the world
		Matrix4 then;
	};
	MeshAnchor currentAnchor;
	std::vector<MeshAnchor> opaqueMeshAnchors;      // one per entry in opaqueMeshes
	std::vector<MeshAnchor> translucentMeshAnchors; // one per entry in translucentMeshes
	struct TexturedMesh
	{
		std::vector<TexturedMeshVertex> vertices;
		struct IDirect3DTexture9* texture;
		MeshAnchor anchor;
		unsigned char meterLevel = 0; // meters only
		bool bMeterFill = false;
	};
	std::vector<TexturedMesh> opaqueTexturedMeshes;
	std::vector<TexturedMesh> translucentTexturedMeshes;
	std::vector<TexturedMesh> additiveTexturedMeshes;
	std::vector<TexturedMesh> meterTexturedMeshes;

	// MVP matrices the current camera is using, must match exactly or 3D elements will be misaligned
	D3DMATRIX world;
	D3DMATRIX view;
	D3DMATRIX projection;
};
