package main

import (
	"context"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"os"
	"os/signal"
	"syscall"

	"github.com/kova-pl/data/tck/runners/go/internal/contract"
	"github.com/kova-pl/data/tck/runners/go/internal/kafka_oracle"
	"github.com/kova-pl/data/tck/runners/go/internal/mysql_oracle"
	"github.com/kova-pl/data/tck/runners/go/internal/pg_oracle"
	"github.com/kova-pl/data/tck/runners/go/internal/redis_oracle"
	"github.com/kova-pl/data/tck/runners/go/internal/sqlite_oracle"
)

type capability struct {
	Status   string   `json:"status"`
	Features []string `json:"features"`
}

type capabilities struct {
	SchemaVersion string                `json:"schema_version"`
	Runner        string                `json:"runner"`
	Version       string                `json:"version"`
	Protocols     map[string]capability `json:"protocols"`
}

func describe() capabilities {
	return capabilities{
		SchemaVersion: contract.SchemaVersion, Runner: "go", Version: "0.1.0",
		Protocols: map[string]capability{
			"pg":     {"active", []string{"simple", "extended", "tx", "scram_sha256", "tls", "sentinel", "savepoint", "pipeline", "listen_notify"}},
			"redis":  {"active", []string{"resp2", "resp3", "pipeline", "push", "binary", "tls", "sentinel", "multi_exec", "blpop", "eval", "subscribe"}},
			"mysql":  {"active", []string{"text_protocol", "prepared_statements", "tx", "tls", "sentinel", "caching_sha2", "multi_result_set", "prepare_loop"}},
			"kafka":  {"active", []string{"produce", "consume", "commit", "idempotent", "tls", "sentinel", "compression", "tombstone", "rebalance"}},
			"sqlite": {"active", []string{"memory", "file", "wal", "prepared", "tx", "savepoint", "sentinel"}},
		},
	}
}

func main() {
	ctx, cancel := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer cancel()
	if err := run(ctx, os.Args[1:], os.Stdout); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
}

func run(ctx context.Context, args []string, stdout io.Writer) error {
	flags := flag.NewFlagSet("go-runner", flag.ContinueOnError)
	flags.SetOutput(io.Discard)
	executeFile := flags.String("execute", "", "path to the request JSON")
	outputFile := flags.String("output", "", "path to write the observation JSON")
	soakRounds := flags.Int("soak-rounds", 1, "sessions to execute in this process")
	soakControl := flags.String("soak-control", "", "wait for one stdin byte before each harness-controlled round")
	caps := flags.Bool("capabilities", false, "write runner capabilities")
	if err := flags.Parse(args); err != nil {
		return err
	}
	if flags.NArg() != 0 {
		return fmt.Errorf("unexpected positional arguments: %q", flags.Args())
	}
	set := make(map[string]bool)
	flags.Visit(func(f *flag.Flag) { set[f.Name] = true })
	executeFlags := 2
	if set["soak-rounds"] {
		executeFlags++
	}
	if set["soak-control"] {
		executeFlags++
	}
	switch {
	case *caps && len(set) == 1:
		return json.NewEncoder(stdout).Encode(describe())
	case *executeFile != "" && *outputFile != "" && len(set) == executeFlags:
		if *soakRounds < 1 || set["soak-control"] && (*soakControl != "stdin" || !set["soak-rounds"]) {
			return errors.New("invalid soak options")
		}
		return executeRounds(ctx, *executeFile, *outputFile, *soakRounds, *soakControl == "stdin")
	default:
		return errors.New("use --capabilities, --execute <request.json> --output <result.json> [--soak-rounds N]")
	}
}

func executeRounds(ctx context.Context, requestPath, outputPath string, rounds int, controlled bool) error {
	for index := range rounds {
		if controlled {
			var signal [1]byte
			if _, err := io.ReadFull(os.Stdin, signal[:]); err != nil {
				if errors.Is(err, io.EOF) {
					return nil
				}
				return err
			}
		}
		path := outputPath
		if !controlled && index+1 < rounds {
			path = fmt.Sprintf("%s.round-%d.json", outputPath, index+1)
		}
		if err := executeSession(ctx, requestPath, path); err != nil {
			return err
		}
	}
	return nil
}

func executeSession(ctx context.Context, requestPath, outputPath string) error {
	req, err := contract.ReadRequest(requestPath)
	if err != nil {
		return fmt.Errorf("read request: %w", err)
	}
	var session contract.Session
	switch req.Protocol {
	case "pg":
		session = pg_oracle.New(req.Target)
	case "redis":
		session = redis_oracle.New(req.Target)
	case "mysql":
		session = mysql_oracle.New(req.Target, req.Steps...)
	case "kafka":
		session = kafka_oracle.New(req)
	case "sqlite":
		session = sqlite_oracle.New(req.Target)
	default:
		return fmt.Errorf("invalid request protocol %q", req.Protocol)
	}
	result, err := contract.Execute(ctx, req, session)
	if err != nil {
		return err
	}
	return contract.WriteJSON(outputPath, result)
}
