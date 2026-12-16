package embed

import (
	"context"
	"net/http"
	"testing"
	"time"

	"se-rag-core/internal/config"
)

// 记录两个 provider 真正发出的每一次请求，包括重试和同一 Worker 的备用端口。
func TestDefaultGatewayStaysOnWorker(t *testing.T) {
	for _, endpoint := range []string{"/embeddings", "/rerank"} {
		for _, scenario := range []string{"timeout", "503", "invalid-json", "old-state"} {
			t.Run(endpoint[1:]+"/"+scenario, func(t *testing.T) {
				t.Setenv("SE_RAG_STATE_DIR", t.TempDir())
				old := breaker
				t.Cleanup(func() { breaker = old })
				breaker = newBreaker()
				cfg := config.DefaultConfig()
				gw := cfg.Gateway
				gw.AttemptTimeout = 20 * time.Millisecond
				gw.FailoverBudget = time.Second
				if scenario == "old-state" {
					// 上次进程使用过的备用网关已从配置中移除，Worker 还在冷却。
					backup := "http://127.0.0.1:8081/v1" + endpoint
					worker := config.GatewayBaseURL + endpoint
					breaker.markOK(backup)
					breaker.markFail(worker, time.Now())
					breaker = newBreaker()
					if !breaker.open(worker, time.Now()) || breaker.preferredFor([]string{backup}, time.Now()) != backup {
						t.Fatal("failed to reload previous gateway state")
					}
				}

				rt := &recordTransport{handler: func(r *http.Request) (*http.Response, error) {
					if r.URL.Hostname() != gatewayHost || r.URL.Path != "/v1"+endpoint {
						t.Errorf("unexpected gateway request: %s", r.URL)
					}
					switch scenario {
					case "timeout":
						<-r.Context().Done()
						return nil, r.Context().Err()
					case "invalid-json":
						return jsonResponse(r, "{"), nil
					case "503":
						resp := jsonResponse(r, "{}")
						resp.StatusCode = http.StatusServiceUnavailable
						return resp, nil
					default:
						resp := jsonResponse(r, "{}")
						resp.StatusCode = http.StatusUnauthorized
						return resp, nil
					}
				}}
				installTransport(t, rt)
				p := cfg.Products[0]
				var err error
				if endpoint == "/embeddings" {
					e, buildErr := NewEmbedderWithGateway(p.Embedder, gw)
					if buildErr != nil {
						t.Fatal(buildErr)
					}
					_, err = e.Embed(context.Background(), []string{"text"})
				} else {
					r, buildErr := NewRerankerWithGateway(p.Reranker, gw)
					if buildErr != nil {
						t.Fatal(buildErr)
					}
					_, err = r.Rerank(context.Background(), "query", []string{"text"}, 1)
				}
				if err == nil || len(rt.requests()) == 0 {
					t.Fatal("expected a failed request to the Worker")
				}
			})
		}
	}
}
