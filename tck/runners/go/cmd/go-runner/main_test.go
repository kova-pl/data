package main

import (
	"bytes"
	"encoding/json"
	"errors"
	"io"
	"os"
	"path/filepath"
	"testing"

	"github.com/kova-pl/data/tck/runners/go/internal/contract"
)

func TestCapabilities(t *testing.T) {
	var stdout bytes.Buffer
	if err := run(t.Context(), []string{"--capabilities"}, &stdout); err != nil {
		t.Fatal(err)
	}
	decoder := json.NewDecoder(&stdout)
	var result capabilities
	if err := decoder.Decode(&result); err != nil {
		t.Fatal(err)
	}
	if result.SchemaVersion != "1.0" || result.Runner != "go" || result.Version != "0.1.0" {
		t.Fatalf("unexpected capabilities: %+v", result)
	}
	if len(result.Protocols) != 5 {
		t.Fatalf("protocols: %+v", result.Protocols)
	}
	for _, protocol := range []string{"pg", "redis", "mysql", "kafka", "sqlite"} {
		p := result.Protocols[protocol]
		if p.Status != "active" || len(p.Features) == 0 {
			t.Errorf("%s capability: %+v", protocol, p)
		}
	}
	var extra any
	if err := decoder.Decode(&extra); !errors.Is(err, io.EOF) {
		t.Fatalf("trailing stdout: %v, %v", extra, err)
	}
}

func TestExecuteSQLite(t *testing.T) {
	req := contract.Request{
		SchemaVersion: "1.0", ScenarioID: "sqlite.cli.01", Protocol: "sqlite", Tier: "l1",
		Target: contract.Target{Database: ":memory:"},
		Steps: []contract.Step{
			{ID: "connect", Op: "connect"},
			{ID: "query", Op: "sqlite.query", SQL: "SELECT 1"},
			{ID: "close", Op: "close"},
		},
	}
	result := executeRequest(t, req)
	if result.ScenarioID != req.ScenarioID || result.Protocol != req.Protocol || result.Status != "completed" {
		t.Fatalf("unexpected result: %+v", result)
	}
	if len(result.Steps) != len(req.Steps) {
		t.Fatalf("unexpected steps: %+v", result.Steps)
	}
	for _, step := range result.Steps {
		if step.Outcome != "ok" {
			t.Errorf("step %s failed: %+v", step.ID, step)
		}
	}
}

func executeRequest(t *testing.T, req contract.Request) contract.Result {
	t.Helper()
	dir := t.TempDir()
	requestPath := filepath.Join(dir, "request.json")
	resultPath := filepath.Join(dir, "result.json")
	if err := contract.WriteJSON(requestPath, req); err != nil {
		t.Fatal(err)
	}
	if err := run(t.Context(), []string{"--execute", requestPath, "--output", resultPath}, io.Discard); err != nil {
		t.Fatal(err)
	}
	data, err := os.ReadFile(resultPath)
	if err != nil {
		t.Fatal(err)
	}
	var result contract.Result
	if err := json.Unmarshal(data, &result); err != nil {
		t.Fatal(err)
	}
	return result
}
