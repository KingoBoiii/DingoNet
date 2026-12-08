#pragma once

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4996)
#endif
#include <steam/steam_api.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

#include <vector>

// Stands in for steam_api's callback manager, which CCallbackBase befriends.
class CCallbackMgr
{
public:
	static void Register(CCallbackBase* callback, int id);
	static void Unregister(CCallbackBase* callback);
	static size_t Count();

	template<typename T>
	static void Dispatch(T& param)
	{
		const std::vector<CCallbackBase*> callbacks = Callbacks();
		for (CCallbackBase* callback : callbacks)
		{
			if (callback->m_iCallback == T::k_iCallback)
			{
				callback->Run(&param);
			}
		}
	}

private:
	static std::vector<CCallbackBase*>& Callbacks();
};
