-- Chay trong Supabase: SQL Editor, dan toan bo roi bam Run.
-- Bang nhan du lieu do ble_scan.py gui len (xem ble/supabase_uploader.py).
create table if not exists public.sensor_readings (
  id          bigint generated always as identity primary key,
  device      text        not null default 'ATT-01',
  measured_at timestamptz not null default now(),   -- gio may tinh luc nhan goi
  rtc_time    text,                                 -- gio TinyRTC trong goi, vd 09:30:15
  rtc_date    text,                                 -- ngay TinyRTC trong goi, vd 05/12/2026
  temp_c      numeric(4,1),                         -- NULL khi DHT11 loi
  hum_pct     numeric(4,1),                         -- NULL khi DHT11 loi
  rssi        int,
  seq         int,
  status      int
);

alter table public.sensor_readings enable row level security;

-- Cap quyen cho khoa anon (can khi project tao voi o "Grant API access to new tables automatically" chua tick).
-- Chay lai nhieu lan van an toan.
grant insert on public.sensor_readings to anon;
-- grant select on public.sensor_readings to anon;   -- bo dau -- cung voi policy "anon doc du lieu" neu muon doc bang khoa anon

-- Khoa "anon" chi duoc GUI them dong. Muon xem du lieu bang khoa anon (vi du dashboard) thi bo dau -- o dong duoi.
drop policy if exists "anon gui du lieu" on public.sensor_readings;   -- de chay lai file khong bi loi
create policy "anon gui du lieu" on public.sensor_readings for insert to anon with check (true);
-- create policy "anon doc du lieu" on public.sensor_readings for select to anon using (true);
