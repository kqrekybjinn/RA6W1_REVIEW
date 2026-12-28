-- Single-device bench mailbox. Existing owner and device checks stay in place.
begin;
alter table ra6w1_private.board
  add column if not exists pending jsonb,
  add column if not exists pending_until timestamptz,
  add column if not exists request_no integer not null default 0;

create or replace function public.ra6w1_request_supply(
  rev bigint, mv integer, ma integer, ovp_mv integer, ocp_ma integer, mode text, enabled boolean)
returns integer language plpgsql security definer set search_path='' as $$
declare b ra6w1_private.board%rowtype;
begin
  perform public.ra6w1_latest();
  if rev is null or mv is null or ma is null or ovp_mv is null or ocp_ma is null or
     mode is null or enabled is null or mode not in ('CV','CC') or
     mv not between 0 and 24000 or ma not between 0 and 3000 or
     ovp_mv not between greatest(100,mv) and 26000 or
     ocp_ma not between greatest(10,ma) and 3500 or
     mv%10<>0 or ma%10<>0 or ovp_mv%10<>0 or ocp_ma%10<>0 then
    raise exception 'Invalid settings';
  end if;
  select * into strict b from ra6w1_private.board where singleton for update;
  if b.received_at is null or b.received_at < clock_timestamp()-interval '20 seconds' or
     (b.sample->'supply'->>'rev')::bigint is distinct from rev then
    raise exception 'Refresh device state';
  end if;
  if b.pending_until>clock_timestamp() then raise exception 'Request pending'; end if;
  update ra6w1_private.board set
    request_no=b.request_no+1,
    pending_until=clock_timestamp()+interval '30 seconds',
    pending=jsonb_build_object('rev',rev,'ack',b.request_no+1,'mv',mv,'ma',ma,
      'ovp_mv',ovp_mv,'ocp_ma',ocp_ma,'mode',mode,'enabled',enabled)
    where singleton;
  return b.request_no+1;
end $$;
revoke all on function public.ra6w1_request_supply(bigint,integer,integer,integer,integer,text,boolean) from public,anon;
grant execute on function public.ra6w1_request_supply(bigint,integer,integer,integer,integer,text,boolean) to authenticated;

create or replace function public.ra6w1_exchange(
  uptime_ms bigint, clock_hz integer, heap_free_bytes integer, heap_min_ever_bytes integer,
  tool_calls bigint, errors bigint, rssi integer, feishu boolean, dns_ok boolean, supply jsonb)
returns jsonb language plpgsql security definer set search_path='' as $$
declare cmd jsonb;
begin
  perform public.ra6w1_report(uptime_ms,clock_hz,heap_free_bytes,heap_min_ever_bytes,
    tool_calls,errors,rssi,feishu,dns_ok);
  update ra6w1_private.board b set sample=b.sample||jsonb_build_object('supply',supply)
    where singleton;
  select pending || jsonb_build_object('ttl_ms',floor(1000*extract(epoch from pending_until-clock_timestamp()))::int)
    into cmd from ra6w1_private.board
    where singleton and pending_until>clock_timestamp() and pending->'rev'=supply->'rev'
    and pending->'ack' is distinct from supply->'ack';
  if cmd is null then
    update ra6w1_private.board set pending=null,pending_until=null where singleton and pending is not null;
  end if;
  return coalesce(cmd,'{}'::jsonb);
end $$;
revoke all on function public.ra6w1_exchange(bigint,integer,integer,integer,bigint,bigint,integer,boolean,boolean,jsonb) from public,authenticated;
grant execute on function public.ra6w1_exchange(bigint,integer,integer,integer,bigint,bigint,integer,boolean,boolean,jsonb) to anon;
commit;
