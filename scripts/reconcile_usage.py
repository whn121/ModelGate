"""Compare a saved gateway summary to an independently obtained upstream aggregate."""
import argparse
import json
from pathlib import Path


def compare(summary, upstream, start, end, provider_tokens):
    if (summary['upstream'], summary['from'], summary['to']) != (upstream, start, end):
        raise ValueError('upstream and half-open UTC window must match the summary')
    known = int(summary['confirmed_total_tokens'])
    state = summary['by_state']
    unresolved = state['unknown']['attempts'] + state['pending']['attempts']
    observed = state['confirmed']['attempts'] + state['not_sent']['attempts'] + unresolved
    if not observed:
        result, code = 'no_observations', 2
    elif unresolved:
        result, code = 'incomplete', 2
    elif known == provider_tokens:
        result, code = 'aggregate_match', 0
    else:
        result, code = 'aggregate_mismatch', 1
    return {'result': result, 'upstream': upstream, 'from': start, 'to': end,
            'confirmed_tokens': known, 'reported_provider_tokens': provider_tokens,
            'provider_minus_confirmed': provider_tokens - known, 'unresolved_attempts': unresolved}, code


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('summary', type=Path, help='saved /admin/usage/reconciliation JSON')
    parser.add_argument('--upstream', required=True, help='gateway upstream ID mapped to this provider export')
    parser.add_argument('--from-ms', type=int, required=True)
    parser.add_argument('--to-ms', type=int, required=True)
    parser.add_argument('--provider-tokens', type=int, required=True)
    args = parser.parse_args()
    if args.provider_tokens < 0 or args.from_ms < 0 or args.to_ms <= args.from_ms:
        parser.error('invalid token total or time window')
    try:
        result, code = compare(json.loads(args.summary.read_text()), args.upstream, args.from_ms,
                               args.to_ms, args.provider_tokens)
    except (OSError, KeyError, TypeError, ValueError) as err:
        parser.error(str(err))
    print(json.dumps(result, sort_keys=True))
    return code


if __name__ == '__main__':
    raise SystemExit(main())
