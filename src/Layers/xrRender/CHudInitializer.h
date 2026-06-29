#pragma once

class CBackend;

class CHudInitializer {
public:
	CHudInitializer(CBackend& cmd_list, bool setup);
	CHudInitializer(CBackend& cmd_list, int setup);
	~CHudInitializer();

	void SetHudMode();
	void SetCamMode();
	void SetDefaultMode();
private:
	void set(int);
	CBackend& cmd_list;
	int b_auto_setup;
	Fmatrix mView_saved;
	Fmatrix mProject_saved;
	Fmatrix mFullTransform_saved;
};
