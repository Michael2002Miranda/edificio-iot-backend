-- =====================================================================
--  UN SOLO INQUILINO ACTIVO POR DEPARTAMENTO
--  Ejecutar en Supabase → SQL Editor
-- =====================================================================

-- 1) Revisar si ya hay duplicados (debe salir 0 filas)
select piso, count(*) as inquilinos
from public.perfiles
where rol = 'residente' and activo and piso is not null
group by piso
having count(*) > 1;

-- 2) Candado en la base de datos
create unique index if not exists un_inquilino_por_piso
on public.perfiles (piso)
where rol = 'residente' and activo = true;

-- 3) Comprobar
select piso, nombre, email, rol, activo
from public.perfiles
where rol = 'residente'
order by piso;
