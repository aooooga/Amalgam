#pragma once
#include "../../../SDK/SDK.h"

struct Material_t
{
	IMaterial* m_pMaterial;

	std::string m_sName;
	std::string m_sVMT;
	bool m_bLocked = false;

	bool m_bStored = false;
	IMaterialVar* m_phongtint = nullptr;
	IMaterialVar* m_envmaptint = nullptr;
	bool m_bInvertCull = false;
	bool m_bBlockOccluded = false;
};

struct RetiredMaterial_t
{
	IMaterial* m_pMaterial;
	int m_iFrame;
};

class CMaterials
{
public:
	void LoadMaterials();
	void UnloadMaterials(bool finalShutdown = true);
	void ReloadMaterials();

	IMaterial* Create(char const* szName, KeyValues* pKV);
	void Remove(IMaterial* pMaterial);
	void DrainRetired(bool bAll = false);
	void StoreStruct(const std::string& sName, const std::string& sVMT, bool bLocked = false);

	void SetColor(Material_t* pMaterial, Color_t tColor);

	Material_t* GetMaterial(uint32_t uHash);
	std::string GetVMT(uint32_t uHash);
	void AddMaterial(const char* sName);
	void EditMaterial(const char* sName, const char* sVMT);
	void RemoveMaterial(const char* sName);

	std::unordered_map<uint32_t, Material_t> m_mMaterials = {};
	std::unordered_mapset<IMaterial*> m_mMatList = {};
	std::vector<RetiredMaterial_t> m_vRetired = {};

	bool m_bLoaded = false;
};

ADD_FEATURE(CMaterials, Materials);