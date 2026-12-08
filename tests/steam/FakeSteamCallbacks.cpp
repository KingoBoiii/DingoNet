#include "FakeSteamCallbacks.h"

#include <algorithm>

void CCallbackMgr::Register(CCallbackBase* callback, int id)
{
	callback->m_nCallbackFlags = static_cast<uint8>(callback->m_nCallbackFlags | CCallbackBase::k_ECallbackFlagsRegistered);
	callback->m_iCallback = id;
	Callbacks().push_back(callback);
}

void CCallbackMgr::Unregister(CCallbackBase* callback)
{
	callback->m_nCallbackFlags = static_cast<uint8>(callback->m_nCallbackFlags & ~CCallbackBase::k_ECallbackFlagsRegistered);
	std::erase(Callbacks(), callback);
}

size_t CCallbackMgr::Count()
{
	return Callbacks().size();
}

std::vector<CCallbackBase*>& CCallbackMgr::Callbacks()
{
	static std::vector<CCallbackBase*> s_Callbacks;
	return s_Callbacks;
}

S_API void S_CALLTYPE SteamAPI_RegisterCallback(CCallbackBase* callback, int id)
{
	CCallbackMgr::Register(callback, id);
}

S_API void S_CALLTYPE SteamAPI_UnregisterCallback(CCallbackBase* callback)
{
	CCallbackMgr::Unregister(callback);
}
