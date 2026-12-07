#pragma once

// The profile selects the next process. Saving from a fallback DX11 process
// must preserve a user's DX12 request.
static u32 requested_graphics_api = 0;
static xr_token graphics_api_tokens[] = {{"dx11", 0}, {"dx12", 1}, {nullptr, 0}};

class CCC_ActiveGraphicsApi final : public IConsole_Command
{
public:
	explicit CCC_ActiveGraphicsApi(LPCSTR name) : IConsole_Command(name) {}
	void Execute(LPCSTR) override { Msg("! r__graphics_api_active is read only"); }
	void Save(IWriter*) override {}
	void Status(TStatus& value) override
	{
#ifdef RAYLINK_DX12
		xr_strcpy(value, "dx12");
#else
		xr_strcpy(value, "dx11");
#endif
	}
};

static void RegisterGraphicsCommands()
{
	CMD3(CCC_Token, "r__graphics_api", &requested_graphics_api, graphics_api_tokens);
	CMD1(CCC_ActiveGraphicsApi, "r__graphics_api_active");
}
