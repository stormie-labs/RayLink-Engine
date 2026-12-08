#pragma once
#include "Object.h"
#include <d3d11.h>
#include <memory>

namespace dx12::scene
{
class Recorder;
struct Submission;
struct QueryPage;
struct QueryPool;

class Query final : public Object
{
public:
    ~Query() override;
    void GetDesc(D3D11_QUERY_DESC* out) const { *out = desc; }
    UINT GetDataSize() const;

private:
    friend class Queries;
    Query(const D3D11_QUERY_DESC&, const std::shared_ptr<QueryPool>&);
    D3D11_QUERY_DESC desc;
    std::weak_ptr<QueryPool> owner;
    std::shared_ptr<QueryPage> page;
    std::shared_ptr<Submission> submission;
    UINT slot{};
    bool ended{};
};

class Queries
{
public:
    explicit Queries(Recorder&);
    HRESULT CreateQuery(const D3D11_QUERY_DESC*, Query**);
    HRESULT Begin(Query*);
    HRESULT End(Query*);
    HRESULT GetData(Query*, void*, UINT, UINT flags = 0);

private:
    HRESULT Prepare(Query*);
    Recorder& queryRecorder;
    std::shared_ptr<QueryPool> pool;
};
}
