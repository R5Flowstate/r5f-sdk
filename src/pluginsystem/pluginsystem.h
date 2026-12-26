#ifndef PLUGINSYSTEM_H
#define PLUGINSYSTEM_H

class CPluginSystem
{
public:
	void Init(void);
	void Shutdown(void);
};

extern CPluginSystem g_PluginSystem;

inline CPluginSystem* PluginSystem(void)
{
	return &g_PluginSystem;
}

#endif // PLUGINSYSTEM_H
