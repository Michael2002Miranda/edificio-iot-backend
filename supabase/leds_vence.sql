-- =====================================================================
--  LED INDIVIDUALES + FECHA DE VENCIMIENTO
--  Ejecutar en Supabase → SQL Editor
-- =====================================================================

-- 1) Tres LED por departamento
alter table public.iluminacion
  add column if not exists led1 boolean not null default false,
  add column if not exists led2 boolean not null default false,
  add column if not exists led3 boolean not null default false;

-- Si el piso estaba encendido, se encienden los tres LED
update public.iluminacion
set led1 = encendido, led2 = encendido, led3 = encendido
where encendido and not led1 and not led2 and not led3;

-- 2) Fecha de vencimiento de la estadía
alter table public.perfiles add column if not exists vence date;

-- 3) Comprobar
select departamento_id, encendido, led1, led2, led3 from public.iluminacion order by departamento_id;
select nombre, email, rol, piso, vence, activo from public.perfiles order by creado_en;
